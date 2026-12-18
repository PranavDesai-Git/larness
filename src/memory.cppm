export module memory;

import std;
import config;
import sys;

export namespace mem {

struct RunRecord {
    std::uint64_t turn_id = 0;
    std::int64_t timestamp = 0;
    std::int32_t rating = 1; // >= 1 normal good run, boosted by /good, <= 0 ignored
    std::string cwd;
    std::string prompt;
    std::string summary;
    std::string tool_trace;
};

struct RunMatch {
    RunRecord record;
    double score = 0.0;
};

class RunStore {
public:
    explicit RunStore();

    std::expected<void, std::string> add(RunRecord rec);
    std::expected<bool, std::string> remove_by_turn(std::uint64_t turn_id);
    std::expected<bool, std::string> boost_last(std::int32_t delta = 2);

    std::vector<RunMatch> query(
        std::string_view text,
        std::string_view cwd = {},
        const std::size_t k = cfg::MEMORY_TOP_K,
        const double min_score = cfg::MEMORY_MIN_SCORE) const
        post(r: r.size() <= k);

    std::string format_context(std::span<const RunMatch> matches) const;
    std::size_t size() const noexcept { return records_.size(); }

private:
    static constexpr std::array<char, 8> MAGIC{'L', 'R', 'U', 'N', '0', '0', '0', '1'};
    static constexpr std::uint32_t MAX_FIELD_BYTES = 4u * 1024u * 1024u;

    std::filesystem::path path_;
    std::vector<RunRecord> records_;
    bool corrupt_header_ = false;
    bool needs_rewrite_ = false;

    void load();
    std::expected<void, std::string> rewrite_file(std::span<const RunRecord> recs) const;
};

} // namespace mem

namespace {

struct SvHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

constexpr bool is_ascii_alnum(unsigned char c) noexcept {
    return (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

constexpr bool is_tok_char(unsigned char c) noexcept {
    return is_ascii_alnum(c) || c == '_' || c == '-' || c == '.';
}

constexpr char to_ascii_lower(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z')
               ? static_cast<char>(c + ('a' - 'A'))
               : static_cast<char>(c);
}

template <typename Fn>
void tokenize_each(std::string_view text, std::string& scratch, Fn&& fn) {
    auto emit = [&]() {
        std::string_view sv{scratch};
        while (!sv.empty() && sv.front() == '.') {
            sv.remove_prefix(1);
        }
        while (!sv.empty() && sv.back() == '.') {
            sv.remove_suffix(1);
        }
        if (sv.size() >= 2 &&
            std::ranges::any_of(sv, [](char ch) {
                return is_ascii_alnum(static_cast<unsigned char>(ch));
            })) {
            contract_assert(sv.size() >= 2);
            fn(sv);
        }
        scratch.clear();
    };

    scratch.clear();
    for (char ch : text) {
        const auto uc = static_cast<unsigned char>(ch);
        if (is_tok_char(uc)) {
            scratch.push_back(to_ascii_lower(uc));
        } else if (!scratch.empty()) {
            emit();
        }
    }
    if (!scratch.empty()) {
        emit();
    }
}

void append_u32(std::vector<char>& buf, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        buf.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
    }
}

void append_u64(std::vector<char>& buf, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
    }
}

std::expected<void, std::string> append_str(
    std::vector<char>& buf,
    std::string_view sv,
    std::uint32_t max_bytes) {
    if (sv.size() > max_bytes) {
        return std::unexpected(
            std::format("RunRecord field exceeds max size ({} > {})", sv.size(), max_bytes));
    }
    append_u32(buf, static_cast<std::uint32_t>(sv.size()));
    buf.insert(buf.end(), sv.begin(), sv.end());
    return {};
}

std::expected<void, std::string> serialize_record(
    std::vector<char>& buf,
    const mem::RunRecord& rec,
    std::uint32_t max_bytes) {
    append_u64(buf, rec.turn_id);
    append_u64(buf, static_cast<std::uint64_t>(rec.timestamp));
    append_u32(buf, static_cast<std::uint32_t>(rec.rating));
    if (auto r = append_str(buf, rec.cwd, max_bytes); !r) return r;
    if (auto r = append_str(buf, rec.prompt, max_bytes); !r) return r;
    if (auto r = append_str(buf, rec.summary, max_bytes); !r) return r;
    if (auto r = append_str(buf, rec.tool_trace, max_bytes); !r) return r;
    return {};
}

bool read_u32(std::istream& in, std::uint32_t& out) {
    std::array<unsigned char, 4> bytes{};
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return false;
    }
    out = static_cast<std::uint32_t>(bytes[0]) |
          (static_cast<std::uint32_t>(bytes[1]) << 8) |
          (static_cast<std::uint32_t>(bytes[2]) << 16) |
          (static_cast<std::uint32_t>(bytes[3]) << 24);
    return true;
}

bool read_u64(std::istream& in, std::uint64_t& out) {
    std::array<unsigned char, 8> bytes{};
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return false;
    }
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out |= static_cast<std::uint64_t>(bytes[i]) << (i * 8);
    }
    return true;
}

bool read_str(std::istream& in, std::string& out, std::uint32_t max_bytes) {
    std::uint32_t len = 0;
    if (!read_u32(in, len) || len > max_bytes) {
        return false;
    }
    out.resize(len);
    if (len == 0) {
        return true;
    }
    return static_cast<bool>(in.read(out.data(), static_cast<std::streamsize>(len)));
}

bool read_record(std::istream& in, mem::RunRecord& rec, std::uint32_t max_bytes) {
    std::uint64_t raw_ts = 0;
    std::uint32_t raw_rating = 0;
    if (!read_u64(in, rec.turn_id)) return false;
    if (!read_u64(in, raw_ts)) return false;
    if (!read_u32(in, raw_rating)) return false;
    rec.timestamp = static_cast<std::int64_t>(raw_ts);
    rec.rating = static_cast<std::int32_t>(raw_rating);
    if (!read_str(in, rec.cwd, max_bytes)) return false;
    if (!read_str(in, rec.prompt, max_bytes)) return false;
    if (!read_str(in, rec.summary, max_bytes)) return false;
    if (!read_str(in, rec.tool_trace, max_bytes)) return false;
    return true;
}

std::string compact_field(std::string_view sv, std::size_t max_chars) {
    std::string out;
    out.reserve(std::min(sv.size(), max_chars + 3));
    bool prev_space = true;
    for (char ch : sv) {
        const bool is_ws = (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t');
        if (is_ws) {
            if (!prev_space) {
                if (out.size() >= max_chars) {
                    out.append("...");
                    return out;
                }
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            if (out.size() >= max_chars) {
                out.append("...");
                return out;
            }
            out.push_back(ch);
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

} // namespace

namespace mem {

RunStore::RunStore()
    : path_(std::format("{}{}/{}", sys::home_dir(), cfg::DATA_REL_DIR, cfg::RUNS_DB_NAME)) {
    load();
}

void RunStore::load() {
    records_.clear();
    corrupt_header_ = false;
    needs_rewrite_ = false;

    std::ifstream in(path_, std::ios::binary);
    if (!in) {
        return;
    }

    std::array<char, 8> hdr{};
    in.read(hdr.data(), static_cast<std::streamsize>(hdr.size()));
    const auto got = in.gcount();
    if (got == 0) {
        return;
    }
    if (got != static_cast<std::streamsize>(MAGIC.size()) || hdr != MAGIC) {
        corrupt_header_ = true;
        return;
    }

    std::streampos valid_end = in.tellg();
    bool partial_trailing = false;

    while (in.peek() != std::char_traits<char>::eof()) {
        RunRecord rec;
        if (!read_record(in, rec, MAX_FIELD_BYTES)) {
            partial_trailing = true;
            break;
        }
        records_.push_back(std::move(rec));
        valid_end = in.tellg();
    }

    in.close();

    if (partial_trailing && valid_end >= 0) {
        std::error_code ec;
        std::filesystem::resize_file(path_, static_cast<std::uintmax_t>(valid_end), ec);
        if (ec) {
            needs_rewrite_ = true;
        }
    }
}

std::expected<void, std::string> RunStore::rewrite_file(std::span<const RunRecord> recs) const {
    std::error_code ec;
    if (!path_.parent_path().empty()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
        if (ec) {
            return std::unexpected(
                std::format("failed to create {}: {}", path_.parent_path().string(), ec.message()));
        }
    }

    std::filesystem::path tmp = path_;
    tmp += ".tmp";

    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return std::unexpected(std::format("failed to open {} for write", tmp.string()));
        }
        out.write(MAGIC.data(), static_cast<std::streamsize>(MAGIC.size()));

        std::vector<char> buf;
        for (const auto& rec : recs) {
            buf.clear();
            if (auto r = serialize_record(buf, rec, MAX_FIELD_BYTES); !r) {
                return r;
            }
            out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
        }

        out.flush();
        if (!out) {
            out.close();
            std::filesystem::remove(tmp, ec);
            return std::unexpected(std::format("failed writing {}", tmp.string()));
        }
    }

    std::filesystem::rename(tmp, path_, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp, rm_ec);
        return std::unexpected(std::format("failed renaming {} -> {}: {}", tmp.string(), path_.string(), ec.message()));
    }
    return {};
}

std::expected<void, std::string> RunStore::add(RunRecord rec) {
    if (corrupt_header_) {
        return std::unexpected(std::format("cannot append to {}: invalid magic header", path_.string()));
    }

    if (needs_rewrite_) {
        std::vector<RunRecord> next = records_;
        next.push_back(rec);
        if (auto r = rewrite_file(next); !r) {
            return r;
        }
        records_ = std::move(next);
        needs_rewrite_ = false;
        return {};
    }

    std::error_code ec;
    if (!path_.parent_path().empty()) {
        std::filesystem::create_directories(path_.parent_path(), ec);
        if (ec) {
            return std::unexpected(
                std::format("failed to create {}: {}", path_.parent_path().string(), ec.message()));
        }
    }

    const bool exists = std::filesystem::exists(path_, ec);
    if (ec) {
        return std::unexpected(std::format("stat failed for {}: {}", path_.string(), ec.message()));
    }
    bool need_header = !exists;
    if (exists) {
        const auto sz = std::filesystem::file_size(path_, ec);
        if (ec) {
            return std::unexpected(std::format("size failed for {}: {}", path_.string(), ec.message()));
        }
        need_header = (sz == 0);
    }

    std::vector<char> buf;
    if (need_header) {
        buf.insert(buf.end(), MAGIC.begin(), MAGIC.end());
    }
    if (auto r = serialize_record(buf, rec, MAX_FIELD_BYTES); !r) {
        return r;
    }

    std::ofstream out(path_, std::ios::binary | (need_header ? std::ios::trunc : std::ios::app));
    if (!out) {
        return std::unexpected(std::format("failed to open {} for append", path_.string()));
    }
    out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
    out.flush();
    if (!out) {
        return std::unexpected(std::format("failed appending record to {}", path_.string()));
    }

    records_.push_back(std::move(rec));
    return {};
}

std::expected<bool, std::string> RunStore::remove_by_turn(std::uint64_t turn_id) {
    const bool found = std::ranges::any_of(
        records_, [turn_id](const RunRecord& r) { return r.turn_id == turn_id; });
    if (!found) {
        return false;
    }

    std::vector<RunRecord> filtered;
    filtered.reserve(records_.size());
    for (const auto& rec : records_) {
        if (rec.turn_id != turn_id) {
            filtered.push_back(rec);
        }
    }

    if (auto r = rewrite_file(filtered); !r) {
        return std::unexpected(r.error());
    }
    records_ = std::move(filtered);
    corrupt_header_ = false;
    needs_rewrite_ = false;
    return true;
}

std::expected<bool, std::string> RunStore::boost_last(std::int32_t delta) {
    if (records_.empty()) {
        return false;
    }
    if (corrupt_header_) {
        return std::unexpected(std::format("cannot update {}: invalid magic header", path_.string()));
    }

    std::vector<RunRecord> updated = records_;
    const auto sum = static_cast<std::int64_t>(updated.back().rating) + static_cast<std::int64_t>(delta);
    constexpr auto lo = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min());
    constexpr auto hi = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max());
    updated.back().rating = static_cast<std::int32_t>(std::clamp(sum, lo, hi));

    if (auto r = rewrite_file(updated); !r) {
        return std::unexpected(r.error());
    }
    records_ = std::move(updated);
    needs_rewrite_ = false;
    return true;
}

std::vector<RunMatch> RunStore::query(
    std::string_view text,
    std::string_view cwd,
    const std::size_t k,
    const double min_score) const {
    if (k == 0 || records_.empty() || text.empty()) {
        return {};
    }

    std::string scratch;
    std::vector<std::string> q_terms;
    std::unordered_map<std::string, std::size_t, SvHash, std::equal_to<>> q_index;
    tokenize_each(text, scratch, [&](std::string_view tok) {
        if (!q_index.contains(tok)) {
            const std::size_t idx = q_terms.size();
            std::string key(tok);
            q_terms.push_back(key);
            q_index.emplace(std::move(key), idx);
        }
    });

    if (q_terms.empty()) {
        return {};
    }

    struct ActiveDoc {
        std::size_t rec_idx = 0;
        std::size_t dl = 0;
        std::vector<std::uint32_t> q_tf;
    };

    std::vector<ActiveDoc> docs;
    docs.reserve(records_.size());
    std::size_t total_dl = 0;
    std::vector<std::size_t> df(q_terms.size(), 0);

    for (std::size_t i = 0; i < records_.size(); ++i) {
        const auto& rec = records_[i];
        if (rec.rating <= 0) {
            continue;
        }

        ActiveDoc doc;
        doc.rec_idx = i;
        doc.q_tf.assign(q_terms.size(), 0);

        auto count_field = [&](std::string_view field) {
            tokenize_each(field, scratch, [&](std::string_view tok) {
                ++doc.dl;
                if (auto it = q_index.find(tok); it != q_index.end()) {
                    ++doc.q_tf[it->second];
                }
            });
        };

        count_field(rec.prompt);
        count_field(rec.summary);
        count_field(rec.tool_trace);

        for (std::size_t j = 0; j < q_terms.size(); ++j) {
            if (doc.q_tf[j] > 0) {
                ++df[j];
            }
        }
        total_dl += doc.dl;
        docs.push_back(std::move(doc));
    }

    if (docs.empty() || total_dl == 0) {
        return {};
    }

    constexpr double k1 = 1.5;
    constexpr double b = 0.75;
    const auto n_docs = static_cast<double>(docs.size());
    const double avgdl = static_cast<double>(total_dl) / n_docs;

    std::vector<double> idf(q_terms.size(), 0.0);
    for (std::size_t j = 0; j < q_terms.size(); ++j) {
        if (df[j] > 0) {
            const auto df_d = static_cast<double>(df[j]);
            idf[j] = std::log(1.0 + (n_docs - df_d + 0.5) / (df_d + 0.5));
        }
    }

    std::vector<RunMatch> matches;
    for (const auto& doc : docs) {
        if (doc.dl == 0) {
            continue;
        }
        double bm25 = 0.0;
        const double dl_ratio = static_cast<double>(doc.dl) / avgdl;
        const double norm = k1 * (1.0 - b + b * dl_ratio);

        for (std::size_t j = 0; j < q_terms.size(); ++j) {
            const std::uint32_t tf = doc.q_tf[j];
            if (tf == 0) {
                continue;
            }
            const auto tf_d = static_cast<double>(tf);
            bm25 += idf[j] * (tf_d * (k1 + 1.0)) / (tf_d + norm);
        }

        if (bm25 <= 0.0) {
            continue;
        }

        const auto& rec = records_[doc.rec_idx];
        const double rating_factor = 1.0 + 0.15 * static_cast<double>(std::clamp(rec.rating - 1, 0, 5));
        const double cwd_bonus = (!cwd.empty() && rec.cwd == cwd) ? 1.15 : 1.0;
        const double final_score = bm25 * rating_factor * cwd_bonus;

        if (final_score >= min_score && final_score > 0.0) {
            matches.push_back(RunMatch{.record = rec, .score = final_score});
        }
    }

    std::ranges::sort(matches, [](const RunMatch& a, const RunMatch& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.record.rating != b.record.rating) return a.record.rating > b.record.rating;
        if (a.record.timestamp != b.record.timestamp) return a.record.timestamp > b.record.timestamp;
        return a.record.turn_id > b.record.turn_id;
    });

    if (matches.size() > k) {
        matches.resize(k);
    }
    return matches;
}

std::string RunStore::format_context(std::span<const RunMatch> matches) const {
    if (matches.empty()) {
        return {};
    }

    std::string out = "<past_successful_runs>\n";
    for (std::size_t i = 0; i < matches.size(); ++i) {
        const auto& m = matches[i];
        const auto& rec = m.record;
        out += std::format("[{}] score={:.2f} rating={} cwd={}\n",
                           i + 1,
                           m.score,
                           rec.rating,
                           rec.cwd.empty() ? "-" : rec.cwd);
        if (!rec.prompt.empty()) {
            out += std::format("Prompt: {}\n", compact_field(rec.prompt, 240));
        }
        if (!rec.summary.empty()) {
            out += std::format("Takeaway: {}\n", compact_field(rec.summary, 480));
        }
        if (!rec.tool_trace.empty()) {
            out += std::format("Tools: {}\n", compact_field(rec.tool_trace, 480));
        }
    }
    out += "</past_successful_runs>\n";
    return out;
}

} // namespace mem
