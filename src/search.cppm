module;
#include <curl/curl.h>

export module search;

import std;
import config;

namespace search {

namespace detail {

[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool ascii_isspace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] constexpr bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

[[nodiscard]] constexpr bool istarts_with(std::string_view s, std::string_view prefix) noexcept {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

[[nodiscard]] constexpr bool icontains(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (iequals(haystack.substr(i, needle.size()), needle)) return true;
    }
    return false;
}

[[nodiscard]] constexpr bool class_has_token(std::string_view class_attr, std::string_view token) noexcept {
    std::size_t i = 0;
    while (i < class_attr.size()) {
        while (i < class_attr.size() && ascii_isspace(class_attr[i])) ++i;
        const std::size_t start = i;
        while (i < class_attr.size() && !ascii_isspace(class_attr[i])) ++i;
        if (i > start && class_attr.substr(start, i - start) == token) return true;
    }
    return false;
}

void truncate_utf8(std::string& s, const std::size_t max_bytes) noexcept {
    if (s.size() <= max_bytes) return;
    std::size_t n = max_bytes;
    std::size_t steps = 0;
    while (n > 0 && steps < 4 && (static_cast<unsigned char>(s[n]) & 0xC0U) == 0x80U) {
        --n;
        ++steps;
    }
    s.resize(n);
}

bool append_utf8(std::string& out, std::uint32_t cp, std::size_t max_chars) {
    if (out.size() >= max_chars) return false;
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
        return true;
    }
    if (cp <= 0x7FFU) {
        if (out.size() + 2 > max_chars) return false;
        out.push_back(static_cast<char>(0xC0U | (cp >> 6)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        return true;
    }
    if (cp <= 0xFFFFU) {
        if (out.size() + 3 > max_chars) return false;
        out.push_back(static_cast<char>(0xE0U | (cp >> 12)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        return true;
    }
    if (cp <= 0x10FFFFU) {
        if (out.size() + 4 > max_chars) return false;
        out.push_back(static_cast<char>(0xF0U | (cp >> 18)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        return true;
    }
    return false;
}

[[nodiscard]] constexpr int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

[[nodiscard]] std::string url_decode_percent(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_val(s[i + 1]);
            const int lo = hex_val(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

[[nodiscard]] std::string decode_basic_entities(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.substr(i).starts_with("&amp;")) {
                out.push_back('&');
                i += 4;
                continue;
            }
            if (s.substr(i).starts_with("&lt;")) {
                out.push_back('<');
                i += 3;
                continue;
            }
            if (s.substr(i).starts_with("&gt;")) {
                out.push_back('>');
                i += 3;
                continue;
            }
            if (s.substr(i).starts_with("&quot;")) {
                out.push_back('"');
                i += 5;
                continue;
            }
            if (s.substr(i).starts_with("&#39;")) {
                out.push_back('\'');
                i += 4;
                continue;
            }
            if (s.substr(i).starts_with("&apos;")) {
                out.push_back('\'');
                i += 5;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

// Find closing '>' of a tag starting at `lt_pos` (where html[lt_pos] == '<'), respecting quotes.
[[nodiscard]] std::size_t find_tag_end(std::string_view html, std::size_t lt_pos) noexcept {
    char quote = '\0';
    for (std::size_t i = lt_pos + 1; i < html.size(); ++i) {
        const char c = html[i];
        if (quote != '\0') {
            if (c == quote) quote = '\0';
        } else {
            if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '>') {
                return i;
            }
        }
    }
    return html.size();
}

[[nodiscard]] constexpr bool is_raw_skip_tag(std::string_view name) noexcept {
    return iequals(name, "script") || iequals(name, "style") ||
           iequals(name, "noscript") || iequals(name, "svg");
}

[[nodiscard]] constexpr bool is_block_tag(std::string_view name) noexcept {
    return iequals(name, "p") || iequals(name, "div") || iequals(name, "li") ||
           iequals(name, "br") || iequals(name, "hr") || iequals(name, "tr") ||
           iequals(name, "blockquote") || iequals(name, "pre") ||
           iequals(name, "section") || iequals(name, "article") ||
           iequals(name, "header") || iequals(name, "footer") ||
           iequals(name, "table") ||
           (name.size() == 2 && ascii_lower(name[0]) == 'h' && name[1] >= '1' && name[1] <= '6');
}

[[nodiscard]] constexpr bool allows_blank_line(std::string_view name) noexcept {
    return iequals(name, "p") || iequals(name, "blockquote") || iequals(name, "pre") ||
           (name.size() == 2 && ascii_lower(name[0]) == 'h' && name[1] >= '1' && name[1] <= '6');
}

// Extract attribute value from an attribute slice (between tag name and '>' / '/>').
[[nodiscard]] std::string_view extract_attr(std::string_view attrs, std::string_view target) noexcept {
    std::size_t i = 0;
    while (i < attrs.size()) {
        while (i < attrs.size() && (ascii_isspace(attrs[i]) || attrs[i] == '/')) ++i;
        if (i >= attrs.size()) break;

        const std::size_t name_start = i;
        while (i < attrs.size() && !ascii_isspace(attrs[i]) && attrs[i] != '=' && attrs[i] != '/') ++i;
        const std::string_view attr_name = attrs.substr(name_start, i - name_start);

        while (i < attrs.size() && ascii_isspace(attrs[i])) ++i;
        std::string_view val;
        if (i < attrs.size() && attrs[i] == '=') {
            ++i;
            while (i < attrs.size() && ascii_isspace(attrs[i])) ++i;
            if (i < attrs.size() && (attrs[i] == '"' || attrs[i] == '\'')) {
                const char q = attrs[i++];
                const std::size_t val_start = i;
                while (i < attrs.size() && attrs[i] != q) ++i;
                val = attrs.substr(val_start, i - val_start);
                if (i < attrs.size()) ++i;
            } else {
                const std::size_t val_start = i;
                while (i < attrs.size() && !ascii_isspace(attrs[i])) ++i;
                val = attrs.substr(val_start, i - val_start);
            }
        }
        if (iequals(attr_name, target)) return val;
    }
    return {};
}

// Find matching closing tag for `tag_name`, starting immediately after its opening tag `>`.
[[nodiscard]] std::string_view find_element_body(std::string_view html, std::size_t body_start, std::string_view tag_name) noexcept {
    std::size_t depth = 1;
    std::size_t i = body_start;
    while (i < html.size()) {
        const std::size_t lt = html.find('<', i);
        if (lt == std::string_view::npos) break;
        if (html.substr(lt).starts_with("<!--")) {
            const std::size_t end_c = html.find("-->", lt + 4);
            i = (end_c == std::string_view::npos) ? html.size() : end_c + 3;
            continue;
        }
        const std::size_t gt = find_tag_end(html, lt);
        if (gt >= html.size()) break;

        std::string_view inside = html.substr(lt + 1, gt - lt - 1);
        while (!inside.empty() && ascii_isspace(inside.front())) inside.remove_prefix(1);
        const bool closing = !inside.empty() && inside.front() == '/';
        if (closing) inside.remove_prefix(1);
        while (!inside.empty() && ascii_isspace(inside.front())) inside.remove_prefix(1);

        std::size_t n = 0;
        while (n < inside.size() && !ascii_isspace(inside[n]) && inside[n] != '/') ++n;
        const std::string_view name = inside.substr(0, n);

        if (iequals(name, tag_name)) {
            if (closing) {
                --depth;
                if (depth == 0) return html.substr(body_start, lt - body_start);
            } else {
                std::string_view trimmed = html.substr(lt + 1, gt - lt - 1);
                while (!trimmed.empty() && ascii_isspace(trimmed.back())) trimmed.remove_suffix(1);
                if (trimmed.empty() || trimmed.back() != '/') ++depth;
            }
        }
        i = gt + 1;
    }
    return html.substr(body_start);
}

[[nodiscard]] std::string decode_ddg_url(std::string_view raw_href) {
    const std::string unescaped = decode_basic_entities(raw_href);
    std::string_view href = unescaped;

    // Extract uddg= redirect target if present.
    std::size_t pos = href.find("?uddg=");
    if (pos == std::string_view::npos) pos = href.find("&uddg=");
    if (pos != std::string_view::npos) {
        pos += 6;
        const std::size_t amp = href.find('&', pos);
        const std::string_view encoded_target = (amp == std::string_view::npos)
            ? href.substr(pos)
            : href.substr(pos, amp - pos);
        return url_decode_percent(encoded_target);
    }

    if (href.starts_with("//")) {
        return std::format("https:{}", href);
    }
    return std::string{href};
}

struct CurlGlobalGuard {
    CURLcode rc;
    CurlGlobalGuard() noexcept : rc{curl_global_init(CURL_GLOBAL_DEFAULT)} {}
    ~CurlGlobalGuard() {
        if (rc == CURLE_OK) curl_global_cleanup();
    }
    CurlGlobalGuard(const CurlGlobalGuard&) = delete;
    CurlGlobalGuard& operator=(const CurlGlobalGuard&) = delete;
};

struct CurlDeleter {
    void operator()(CURL* h) const noexcept {
        if (h) curl_easy_cleanup(h);
    }
};

struct WriteState {
    std::string* buf;
    std::size_t max_bytes;
    bool truncated = false;
};

std::size_t write_cb(char* ptr, std::size_t size, std::size_t nmemb, void* userdata) {
    const std::size_t total = size * nmemb;
    if (total == 0) return 0;

    auto* state = static_cast<WriteState*>(userdata);
    if (state->buf->size() >= state->max_bytes) {
        state->truncated = true;
        return 0;
    }
    const std::size_t avail = state->max_bytes - state->buf->size();
    if (total > avail) {
        state->buf->append(ptr, avail);
        state->truncated = true;
        return avail;
    }
    state->buf->append(ptr, total);
    return total;
}

[[nodiscard]] bool looks_like_bot_challenge(std::string_view html) noexcept {
    return icontains(html, "anomaly-modal") ||
           icontains(html, "bots use DuckDuckGo") ||
           icontains(html, "challenge-form");
}

} // namespace detail

} // namespace search

export namespace search {

struct SearchResult {
    std::string title;
    std::string url;
    std::string snippet;
};

[[nodiscard]] std::expected<std::string, std::string> http_get(
    std::string_view url,
    const std::size_t max_bytes = cfg::HTTP_MAX_BYTES)
    pre(!url.empty())
    pre(max_bytes > 0)
    post(r: !r || r->size() <= max_bytes)
{
    static const detail::CurlGlobalGuard global_guard;
    if (global_guard.rc != CURLE_OK) {
        return std::unexpected(std::format("curl_global_init failed: {}", curl_easy_strerror(global_guard.rc)));
    }

    std::unique_ptr<CURL, detail::CurlDeleter> curl{curl_easy_init()};
    if (!curl) {
        return std::unexpected("curl_easy_init failed");
    }

    const std::string url_str{url};
    std::string body;
    body.reserve(std::min<std::size_t>(max_bytes, 16384));
    detail::WriteState state{&body, max_bytes, false};

    curl_easy_setopt(curl.get(), CURLOPT_URL, url_str.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64) larness/1.0");
    curl_easy_setopt(curl.get(), CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, detail::write_cb);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &state);

    const CURLcode rc = curl_easy_perform(curl.get());
    if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && state.truncated)) {
        return std::unexpected(std::format("HTTP request failed: {}", curl_easy_strerror(rc)));
    }

    long status_code = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status_code);
    if (status_code >= 400) {
        return std::unexpected(std::format("HTTP {}", status_code));
    }

    return body;
}

[[nodiscard]] std::string url_encode(const std::string_view s)
    post(r: r.size() >= s.size())
{
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (const unsigned char uc : s) {
        if ((uc >= 'A' && uc <= 'Z') ||
            (uc >= 'a' && uc <= 'z') ||
            (uc >= '0' && uc <= '9') ||
            uc == '-' || uc == '_' || uc == '.' || uc == '~') {
            out.push_back(static_cast<char>(uc));
        } else {
            out.push_back('%');
            out.push_back(hex[(uc >> 4) & 0x0FU]);
            out.push_back(hex[uc & 0x0FU]);
        }
    }
    return out;
}

[[nodiscard]] std::string html_to_text(
    std::string_view html,
    const std::size_t max_chars = cfg::FETCH_MAX_CHARS)
    post(r: r.size() <= max_chars)
{
    if (max_chars == 0 || html.empty()) return {};

    std::string out;
    out.reserve(std::min<std::size_t>(html.size() / 2 + 64, max_chars));

    bool pending_space = false;
    std::size_t newline_count = 2;
    bool in_pre = false;

    const auto emit_space = [&]() noexcept {
        if (newline_count == 0) pending_space = true;
    };

    const auto emit_newline = [&](bool blank_ok) {
        pending_space = false;
        if (out.empty() || out.size() >= max_chars) return;
        if (newline_count == 0) {
            out.push_back('\n');
            newline_count = 1;
        } else if (blank_ok && newline_count == 1) {
            out.push_back('\n');
            newline_count = 2;
        }
    };

    const auto flush_space = [&]() {
        if (pending_space && newline_count == 0 && out.size() < max_chars) {
            out.push_back(' ');
        }
        pending_space = false;
    };

    const auto emit_char = [&](char c) {
        if (out.size() >= max_chars) return;
        flush_space();
        if (out.size() < max_chars) {
            out.push_back(c);
            newline_count = 0;
        }
    };

    const auto emit_sv = [&](std::string_view sv) {
        for (const char c : sv) emit_char(c);
    };

    std::size_t i = 0;
    while (i < html.size() && out.size() < max_chars) {
        const char c = html[i];

        if (c == '<') {
            // HTML comment <!-- ... -->
            if (html.substr(i).starts_with("<!--")) {
                const std::size_t end_c = html.find("-->", i + 4);
                i = (end_c == std::string_view::npos) ? html.size() : end_c + 3;
                continue;
            }

            const std::size_t gt = detail::find_tag_end(html, i);
            if (gt >= html.size()) break;

            std::string_view inside = html.substr(i + 1, gt - i - 1);
            std::string_view trimmed_end = inside;
            while (!trimmed_end.empty() && detail::ascii_isspace(trimmed_end.back())) {
                trimmed_end.remove_suffix(1);
            }
            const bool self_closing = !trimmed_end.empty() && trimmed_end.back() == '/';

            while (!inside.empty() && detail::ascii_isspace(inside.front())) inside.remove_prefix(1);
            const bool closing = !inside.empty() && inside.front() == '/';
            if (closing) inside.remove_prefix(1);
            while (!inside.empty() && detail::ascii_isspace(inside.front())) inside.remove_prefix(1);

            std::size_t n = 0;
            while (n < inside.size() && !detail::ascii_isspace(inside[n]) && inside[n] != '/') ++n;
            const std::string_view tag_name = inside.substr(0, n);

            i = gt + 1;

            if (!closing && !self_closing && detail::is_raw_skip_tag(tag_name)) {
                // Skip raw content until matching </tag_name>
                while (i < html.size()) {
                    const std::size_t next_lt = html.find("</", i);
                    if (next_lt == std::string_view::npos) {
                        i = html.size();
                        break;
                    }
                    const std::size_t after = next_lt + 2;
                    if (after + tag_name.size() <= html.size() &&
                        detail::iequals(html.substr(after, tag_name.size()), tag_name)) {
                        std::size_t k = after + tag_name.size();
                        while (k < html.size() && detail::ascii_isspace(html[k])) ++k;
                        if (k < html.size() && html[k] == '>') {
                            i = k + 1;
                            break;
                        }
                    }
                    i = next_lt + 2;
                }
                continue;
            }

            if (detail::iequals(tag_name, "pre")) {
                in_pre = !closing && !self_closing;
            }

            if (detail::is_block_tag(tag_name)) {
                const bool blank_ok = closing && detail::allows_blank_line(tag_name);
                emit_newline(blank_ok);
            }
            continue;
        }

        if (c == '&') {
            const std::size_t semi = html.find(';', i + 1);
            if (semi != std::string_view::npos && semi - i <= 12) {
                const std::string_view ent = html.substr(i + 1, semi - i - 1);
                bool decoded = true;
                if (ent == "amp") {
                    emit_char('&');
                } else if (ent == "lt") {
                    emit_char('<');
                } else if (ent == "gt") {
                    emit_char('>');
                } else if (ent == "quot") {
                    emit_char('"');
                } else if (ent == "apos") {
                    emit_char('\'');
                } else if (ent == "nbsp") {
                    emit_space();
                } else if (ent == "ndash") {
                    emit_char('-');
                } else if (ent == "mdash") {
                    emit_sv("--");
                } else if (ent == "hellip") {
                    emit_sv("...");
                } else if (ent.size() >= 2 && ent[0] == '#') {
                    std::uint32_t cp = 0;
                    bool valid_num = false;
                    if (ent.size() >= 3 && (ent[1] == 'x' || ent[1] == 'X')) {
                        valid_num = true;
                        for (std::size_t k = 2; k < ent.size(); ++k) {
                            const int hv = detail::hex_val(ent[k]);
                            if (hv < 0) { valid_num = false; break; }
                            cp = (cp << 4) | static_cast<std::uint32_t>(hv);
                            if (cp > 0x10FFFFU) { valid_num = false; break; }
                        }
                    } else {
                        valid_num = true;
                        for (std::size_t k = 1; k < ent.size(); ++k) {
                            if (ent[k] < '0' || ent[k] > '9') { valid_num = false; break; }
                            cp = cp * 10U + static_cast<std::uint32_t>(ent[k] - '0');
                            if (cp > 0x10FFFFU) { valid_num = false; break; }
                        }
                    }
                    if (valid_num && cp > 0 && cp <= 0x10FFFFU && !(cp >= 0xD800U && cp <= 0xDFFFU)) {
                        if (cp == 0xA0U || cp == '\t' || cp == '\r') {
                            emit_space();
                        } else if (cp == '\n') {
                            if (in_pre) emit_newline(true);
                            else emit_space();
                        } else {
                            flush_space();
                            if (!detail::append_utf8(out, cp, max_chars)) {
                                i = html.size();
                                break;
                            }
                            newline_count = 0;
                        }
                    } else {
                        decoded = false;
                    }
                } else {
                    decoded = false;
                }

                if (decoded) {
                    i = semi + 1;
                    continue;
                }
            }
            emit_char('&');
            ++i;
            continue;
        }

        if (c == '\n') {
            if (in_pre) emit_newline(true);
            else emit_space();
            ++i;
            continue;
        }

        if (detail::ascii_isspace(c)) {
            emit_space();
            ++i;
            continue;
        }

        emit_char(c);
        ++i;
    }

    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    detail::truncate_utf8(out, max_chars);
    return out;
}

[[nodiscard]] std::expected<std::vector<SearchResult>, std::string> web_search(
    std::string_view query,
    const std::size_t max_results = 6)
    post(r: !r || r->size() <= max_results)
{
    if (query.empty()) {
        return std::unexpected("Search query cannot be empty");
    }
    if (max_results == 0) {
        return std::vector<SearchResult>{};
    }

    const auto parse_ddg_html = [max_results](std::string_view html) -> std::vector<SearchResult> {
        std::vector<SearchResult> results;
        results.reserve(std::min<std::size_t>(max_results, 16));

        std::size_t i = 0;
        while (i < html.size()) {
            const std::size_t lt = html.find('<', i);
            if (lt == std::string_view::npos) break;

            if (html.substr(lt).starts_with("<!--")) {
                const std::size_t end_c = html.find("-->", lt + 4);
                i = (end_c == std::string_view::npos) ? html.size() : end_c + 3;
                continue;
            }

            const std::size_t gt = detail::find_tag_end(html, lt);
            if (gt >= html.size()) break;

            std::string_view inside = html.substr(lt + 1, gt - lt - 1);
            while (!inside.empty() && detail::ascii_isspace(inside.front())) inside.remove_prefix(1);
            if (inside.empty() || inside.front() == '/' || inside.front() == '!') {
                i = gt + 1;
                continue;
            }

            std::size_t n = 0;
            while (n < inside.size() && !detail::ascii_isspace(inside[n]) && inside[n] != '/') ++n;
            const std::string_view tag_name = inside.substr(0, n);
            const std::string_view attrs = inside.substr(n);
            const std::string_view cls = detail::extract_attr(attrs, "class");

            if (!cls.empty()) {
                if (detail::iequals(tag_name, "a") &&
                    (detail::class_has_token(cls, "result__a") || detail::class_has_token(cls, "result-link"))) {
                    if (results.size() >= max_results) break;

                    const std::string_view href = detail::extract_attr(attrs, "href");
                    const std::string_view body = detail::find_element_body(html, gt + 1, tag_name);
                    std::string title = html_to_text(body, 512);
                    std::string clean_url = detail::decode_ddg_url(href);

                    if (!title.empty() &&
                        (detail::istarts_with(clean_url, "http://") || detail::istarts_with(clean_url, "https://")) &&
                        !detail::icontains(clean_url, "duckduckgo.com/y.js")) {
                        results.push_back(SearchResult{
                            .title = std::move(title),
                            .url = std::move(clean_url),
                            .snippet = {},
                        });
                    }
                    i = static_cast<std::size_t>(body.data() - html.data()) + body.size();
                    continue;
                }

                if (detail::class_has_token(cls, "result__snippet") || detail::class_has_token(cls, "result-snippet")) {
                    const std::string_view body = detail::find_element_body(html, gt + 1, tag_name);
                    if (!results.empty() && results.back().snippet.empty()) {
                        results.back().snippet = html_to_text(body, 1024);
                        if (results.size() >= max_results) break;
                    }
                    i = static_cast<std::size_t>(body.data() - html.data()) + body.size();
                    continue;
                }
            }

            i = gt + 1;
        }
        return results;
    };

    const std::string encoded = url_encode(query);
    const std::string html_url = std::format("https://html.duckduckgo.com/html/?q={}", encoded);
    auto resp = http_get(html_url);

    bool need_fallback = !resp.has_value() || resp->empty() || detail::looks_like_bot_challenge(*resp);
    std::vector<SearchResult> results;
    if (!need_fallback) {
        results = parse_ddg_html(*resp);
        if (results.empty()) need_fallback = true;
    }

    if (need_fallback) {
        const std::string lite_url = std::format("https://lite.duckduckgo.com/lite/?q={}", encoded);
        auto lite_resp = http_get(lite_url);
        if (!lite_resp) {
            if (!resp) return std::unexpected(lite_resp.error());
            if (detail::looks_like_bot_challenge(*resp)) {
                return std::unexpected("DuckDuckGo search blocked by bot challenge");
            }
            return results;
        }
        if (detail::looks_like_bot_challenge(*lite_resp)) {
            return std::unexpected("DuckDuckGo search blocked by bot challenge");
        }
        results = parse_ddg_html(*lite_resp);
    }

    return results;
}

[[nodiscard]] std::expected<std::string, std::string> fetch_url(
    std::string_view url,
    const std::size_t max_chars = cfg::FETCH_MAX_CHARS)
    post(r: !r || r->size() <= max_chars)
{
    if (!detail::istarts_with(url, "http://") && !detail::istarts_with(url, "https://")) {
        return std::unexpected("Invalid URL scheme: expected http:// or https://");
    }
    const std::size_t scheme_end = url.find("://");
    if (scheme_end == std::string_view::npos || scheme_end + 3 >= url.size()) {
        return std::unexpected("Invalid URL: missing host");
    }
    if (max_chars == 0) return std::string{};

    auto body = http_get(url);
    if (!body) return std::unexpected(std::move(body.error()));

    const std::string_view head = std::string_view{*body}.substr(0, std::min<std::size_t>(body->size(), 4096));
    if (detail::icontains(head, "<html") ||
        detail::icontains(head, "<!doctype") ||
        detail::icontains(head, "<body")) {
        return html_to_text(*body, max_chars);
    }

    detail::truncate_utf8(*body, max_chars);
    return body;
}

} // namespace search
