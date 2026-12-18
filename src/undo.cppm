export module undo;

import std;
import config;
import sys;

namespace undo {

struct ManifestRecord {
    std::uint8_t existed{0};
    std::uint32_t perms{0};
    std::string abs_path;
    std::uint64_t blob_idx{0};
};

template <typename T>
bool write_pod(std::ostream& out, const T& val) {
    const auto bytes = std::bit_cast<std::array<char, sizeof(T)>>(val);
    return static_cast<bool>(out.write(bytes.data(), static_cast<std::streamsize>(bytes.size())));
}

template <typename T>
bool read_pod(std::istream& in, T& val) {
    std::array<char, sizeof(T)> bytes{};
    if (!in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return false;
    }
    val = std::bit_cast<T>(bytes);
    return true;
}

std::optional<std::uint64_t> parse_turn_id(const std::filesystem::path& dir_path) {
    const std::string name = dir_path.filename().string();
    constexpr std::string_view prefix = "turn_";
    if (!name.starts_with(prefix) || name.size() == prefix.size()) {
        return std::nullopt;
    }
    const std::string_view digits = std::string_view(name).substr(prefix.size());
    std::uint64_t id = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), id);
    if (ec != std::errc{} || ptr != digits.data() + digits.size()) {
        return std::nullopt;
    }
    return id;
}

std::expected<void, std::string> copy_file_bytes(
    const std::filesystem::path& src,
    const std::filesystem::path& dst)
    pre(!src.empty() && !dst.empty())
{
    std::ifstream in(src, std::ios::binary);
    if (!in) {
        return std::unexpected(std::format("undo: failed to open {} for reading", src.string()));
    }
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out) {
        return std::unexpected(std::format("undo: failed to open {} for writing", dst.string()));
    }

    std::array<char, 65536> buf{};
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0 && !out.write(buf.data(), n)) {
            return std::unexpected(std::format("undo: failed writing {}", dst.string()));
        }
    }
    if (in.bad()) {
        return std::unexpected(std::format("undo: failed reading {}", src.string()));
    }
    if (!out.flush()) {
        return std::unexpected(std::format("undo: failed flushing {}", dst.string()));
    }
    return {};
}

std::expected<void, std::string> append_record(
    const std::filesystem::path& manifest_path,
    const ManifestRecord& rec)
{
    std::ofstream out(manifest_path, std::ios::binary | std::ios::app);
    if (!out) {
        return std::unexpected(std::format("undo: failed to open manifest {}", manifest_path.string()));
    }
    const auto path_len = static_cast<std::uint64_t>(rec.abs_path.size());
    const bool ok = write_pod(out, rec.existed)
        && write_pod(out, rec.perms)
        && write_pod(out, path_len)
        && static_cast<bool>(out.write(rec.abs_path.data(), static_cast<std::streamsize>(rec.abs_path.size())))
        && write_pod(out, rec.blob_idx)
        && static_cast<bool>(out.flush());
    if (!ok) {
        return std::unexpected(std::format("undo: failed writing manifest {}", manifest_path.string()));
    }
    return {};
}

std::expected<std::vector<ManifestRecord>, std::string> read_manifest(
    const std::filesystem::path& manifest_path)
{
    std::ifstream in(manifest_path, std::ios::binary);
    if (!in) {
        return std::unexpected(std::format("undo: failed to open manifest {}", manifest_path.string()));
    }

    std::vector<ManifestRecord> records;
    while (in.peek() != std::char_traits<char>::eof()) {
        ManifestRecord rec;
        std::uint64_t path_len = 0;
        if (!read_pod(in, rec.existed) || !read_pod(in, rec.perms) || !read_pod(in, path_len)) {
            return std::unexpected(std::format("undo: corrupt manifest header in {}", manifest_path.string()));
        }
        if (path_len > 1'048'576ULL) {
            return std::unexpected(std::format("undo: invalid path length in {}", manifest_path.string()));
        }
        rec.abs_path.resize(static_cast<std::size_t>(path_len));
        if (path_len > 0 && !in.read(rec.abs_path.data(), static_cast<std::streamsize>(path_len))) {
            return std::unexpected(std::format("undo: truncated path in {}", manifest_path.string()));
        }
        if (!read_pod(in, rec.blob_idx)) {
            return std::unexpected(std::format("undo: truncated blob index in {}", manifest_path.string()));
        }
        records.push_back(std::move(rec));
    }
    return records;
}

std::filesystem::path resolve_undo_dir() {
    std::string home = sys::home_dir();
    while (home.size() > 1 && home.back() == '/') {
        home.pop_back();
    }
    std::string_view rel = cfg::DATA_REL_DIR;
    if (home == "/" && rel.starts_with('/')) {
        rel.remove_prefix(1);
    }
    return std::filesystem::path(std::format("{}{}/{}", home, rel, cfg::UNDO_DIR_NAME))
        .lexically_normal();
}

} // namespace undo

export namespace undo {

struct TurnJournal {
    explicit TurnJournal()
        : base_dir_(resolve_undo_dir())
        , current_turn_(scan_turns(false).value_or(0)) {}

    std::expected<void, std::string> begin_turn(const std::uint64_t turn_id)
        pre(turn_id > 0)
        post(r: !r || (current_turn() == turn_id && touched_count() == 0))
    {
        const auto dir = turn_dir(turn_id);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        if (ec) {
            return std::unexpected(std::format("undo: failed to clean {}: {}", dir.string(), ec.message()));
        }
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            return std::unexpected(std::format("undo: failed to create {}: {}", dir.string(), ec.message()));
        }
        current_turn_ = turn_id;
        turn_active_ = true;
        blob_counter_ = 0;
        tracked_.clear();
        return {};
    }

    std::expected<void, std::string> snapshot_before_write(const std::filesystem::path& target) {
        if (target.empty()) {
            return std::unexpected("undo: empty target path");
        }
        if (!turn_active_) {
            if (auto res = begin_turn(current_turn_ + 1); !res) {
                return res;
            }
        }

        std::error_code ec;
        const auto abs_base = std::filesystem::absolute(target, ec);
        if (ec) {
            return std::unexpected(std::format("undo: failed to resolve {}: {}", target.string(), ec.message()));
        }
        const auto abs = std::filesystem::weakly_canonical(abs_base, ec);
        if (ec) {
            return std::unexpected(std::format("undo: failed to canonicalize {}: {}", target.string(), ec.message()));
        }

        const std::string abs_str = abs.string();
        if (tracked_.contains(abs_str)) {
            return {};
        }

        const auto st = std::filesystem::status(abs, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            return std::unexpected(std::format("undo: failed to stat {}: {}", abs_str, ec.message()));
        }

        ManifestRecord rec;
        rec.abs_path = abs_str;

        const auto dir = turn_dir(current_turn_);
        if (std::filesystem::exists(st)) {
            if (!std::filesystem::is_regular_file(st)) {
                return std::unexpected(std::format("undo: cannot snapshot non-regular file {}", abs_str));
            }
            rec.existed = 1;
            rec.perms = static_cast<std::uint32_t>(st.permissions() & std::filesystem::perms::mask);
            rec.blob_idx = blob_counter_;

            const auto blob_path = dir / std::format("blob_{}.dat", rec.blob_idx);
            if (auto res = copy_file_bytes(abs, blob_path); !res) {
                return res;
            }
            ++blob_counter_;
        }

        if (auto res = append_record(dir / "manifest.bin", rec); !res) {
            return res;
        }
        tracked_.insert(abs_str);
        return {};
    }

    std::uint64_t current_turn() const {
        return current_turn_;
    }

    std::size_t touched_count() const {
        return tracked_.size();
    }

    std::expected<std::string, std::string> undo_last_turn() {
        const auto target_turn = last_undoable_turn();
        if (!target_turn) {
            return std::unexpected("undo: no undoable turn found");
        }

        const auto dir = turn_dir(*target_turn);
        auto records_res = read_manifest(dir / "manifest.bin");
        if (!records_res) {
            return std::unexpected(records_res.error());
        }
        if (records_res->empty()) {
            return std::unexpected(std::format("undo: turn {} manifest is empty", *target_turn));
        }

        std::vector<std::string> actions;
        actions.reserve(records_res->size());

        for (const auto& rec : std::views::reverse(*records_res)) {
            const std::filesystem::path target_path(rec.abs_path);
            std::error_code ec;

            if (rec.existed == 0) {
                std::filesystem::remove(target_path, ec);
                if (ec) {
                    return std::unexpected(std::format("undo: failed to remove {}: {}", rec.abs_path, ec.message()));
                }
                actions.push_back(std::format("removed {}", rec.abs_path));
                continue;
            }

            if (target_path.has_parent_path()) {
                std::filesystem::create_directories(target_path.parent_path(), ec);
                if (ec) {
                    return std::unexpected(std::format(
                        "undo: failed to create parent dir for {}: {}", rec.abs_path, ec.message()));
                }
            }

            const auto blob_path = dir / std::format("blob_{}.dat", rec.blob_idx);
            if (auto res = copy_file_bytes(blob_path, target_path); !res) {
                return std::unexpected(res.error());
            }

            const auto perms = static_cast<std::filesystem::perms>(rec.perms) & std::filesystem::perms::mask;
            std::filesystem::permissions(target_path, perms, std::filesystem::perm_options::replace, ec);
            if (ec) {
                return std::unexpected(std::format(
                    "undo: failed to restore permissions on {}: {}", rec.abs_path, ec.message()));
            }
            actions.push_back(std::format("restored {}", rec.abs_path));
        }

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        if (ec) {
            return std::unexpected(std::format("undo: failed to clean {}: {}", dir.string(), ec.message()));
        }

        if (turn_active_ && *target_turn == current_turn_) {
            turn_active_ = false;
            blob_counter_ = 0;
            tracked_.clear();
        }
        current_turn_ = scan_turns(false).value_or(0);

        std::string summary = std::format(
            "reverted turn {} ({} file{}):\n",
            *target_turn,
            actions.size(),
            actions.size() == 1 ? "" : "s");
        for (const auto& act : actions) {
            summary += std::format("  {}\n", act);
        }
        return summary;
    }

    std::optional<std::uint64_t> last_undoable_turn() const {
        return scan_turns(true);
    }

private:
    std::filesystem::path base_dir_;
    std::uint64_t current_turn_{0};
    bool turn_active_{false};
    std::uint64_t blob_counter_{0};
    std::unordered_set<std::string> tracked_;

    std::filesystem::path turn_dir(const std::uint64_t turn_id) const {
        return base_dir_ / std::format("turn_{}", turn_id);
    }

    std::optional<std::uint64_t> scan_turns(const bool require_nonempty_manifest) const {
        std::error_code ec;
        if (!std::filesystem::is_directory(base_dir_, ec)) {
            return std::nullopt;
        }

        std::optional<std::uint64_t> highest;
        for (const auto& entry : std::filesystem::directory_iterator(base_dir_, ec)) {
            if (ec) {
                break;
            }
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) {
                continue;
            }
            const auto id = parse_turn_id(entry.path());
            if (!id) {
                continue;
            }
            if (require_nonempty_manifest) {
                const auto manifest = entry.path() / "manifest.bin";
                if (!std::filesystem::is_regular_file(manifest, entry_ec)
                    || std::filesystem::file_size(manifest, entry_ec) == 0
                    || entry_ec) {
                    continue;
                }
            }
            if (!highest || *id > *highest) {
                highest = *id;
            }
        }
        return highest;
    }
};

} // namespace undo
