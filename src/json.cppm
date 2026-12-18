export module json;

import std;

export namespace json {

inline constexpr std::size_t MAX_DEPTH = 64;

struct Value;
using Array = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;

struct Value {
    std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> data;

    Value() noexcept = default;
    Value(std::nullptr_t) noexcept : data(nullptr) {}
    Value(bool b) noexcept : data(b) {}

    template <std::integral T>
        requires (!std::same_as<std::remove_cvref_t<T>, bool>)
    Value(T i) noexcept : data(static_cast<std::int64_t>(i)) {}

    Value(double d) noexcept : data(d) {}
    Value(const char* s) : data(s ? std::string{s} : std::string{}) {}
    Value(std::string s) noexcept : data(std::move(s)) {}
    Value(std::string_view sv) : data(std::string{sv}) {}
    Value(Array a) noexcept : data(std::move(a)) {}
    Value(Object o) noexcept : data(std::move(o)) {}

    bool operator==(const Value&) const = default;

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(data); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data); }
    [[nodiscard]] bool is_int() const noexcept { return std::holds_alternative<std::int64_t>(data); }
    [[nodiscard]] bool is_number() const noexcept { return is_int() || std::holds_alternative<double>(data); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<Array>(data); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<Object>(data); }

    [[nodiscard]] std::optional<std::string_view> as_str() const noexcept {
        if (const auto* p = std::get_if<std::string>(&data)) {
            return std::string_view{*p};
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::int64_t> as_int() const noexcept {
        if (const auto* p = std::get_if<std::int64_t>(&data)) {
            return *p;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<double> as_double() const noexcept {
        if (const auto* d = std::get_if<double>(&data)) {
            return *d;
        }
        if (const auto* i = std::get_if<std::int64_t>(&data)) {
            return static_cast<double>(*i);
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<bool> as_bool() const noexcept {
        if (const auto* p = std::get_if<bool>(&data)) {
            return *p;
        }
        return std::nullopt;
    }

    [[nodiscard]] const Array* as_array() const noexcept {
        return std::get_if<Array>(&data);
    }

    [[nodiscard]] const Object* as_object() const noexcept {
        return std::get_if<Object>(&data);
    }

    [[nodiscard]] const Value* get(std::string_view key) const noexcept {
        const auto* obj = as_object();
        if (!obj) {
            return nullptr;
        }
        for (const auto& [k, v] : *obj | std::views::reverse) {
            if (k == key) {
                return &v;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::optional<std::string_view> get_str(std::string_view key) const noexcept {
        if (const auto* v = get(key)) {
            return v->as_str();
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::int64_t> get_int(std::string_view key) const noexcept {
        if (const auto* v = get(key)) {
            return v->as_int();
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<bool> get_bool(std::string_view key) const noexcept {
        if (const auto* v = get(key)) {
            return v->as_bool();
        }
        return std::nullopt;
    }
};

[[nodiscard]] std::string escape(std::string_view s)
    post(r: r.size() >= 2 && r.front() == '"' && r.back() == '"');

[[nodiscard]] std::string dump(const Value& v, int indent = -1)
    post(r: !r.empty());

[[nodiscard]] std::expected<Value, std::string> parse(std::string_view input);

} // namespace json

namespace json {

namespace {

[[nodiscard]] constexpr bool is_ws(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

[[nodiscard]] constexpr bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr std::optional<std::uint32_t> hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return static_cast<std::uint32_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<std::uint32_t>(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return static_cast<std::uint32_t>(c - 'A' + 10);
    return std::nullopt;
}

void append_utf8(std::string& out, std::uint32_t cp)
    pre(cp <= 0x10FFFFu && (cp < 0xD800u || cp > 0xDFFFu))
{
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void append_escaped(std::string& out, std::string_view s) {
    static constexpr char HEX[] = "0123456789abcdef";
    out.push_back('"');
    for (const char ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (uc < 0x20u) {
                    out.append("\\u00");
                    out.push_back(HEX[(uc >> 4) & 0x0Fu]);
                    out.push_back(HEX[uc & 0x0Fu]);
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
}

void dump_impl(const Value& v, std::string& out, int indent, std::size_t depth) {
    std::visit(
        [&](const auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::same_as<T, std::nullptr_t>) {
                out.append("null");
            } else if constexpr (std::same_as<T, bool>) {
                out.append(val ? "true" : "false");
            } else if constexpr (std::same_as<T, std::int64_t>) {
                char buf[32];
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), val);
                contract_assert(ec == std::errc{});
                out.append(buf, ptr);
            } else if constexpr (std::same_as<T, double>) {
                if (!std::isfinite(val)) {
                    out.append("null");
                    return;
                }
                char buf[64];
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), val);
                contract_assert(ec == std::errc{});
                std::string_view sv{buf, static_cast<std::size_t>(ptr - buf)};
                out.append(sv);
                if (sv.find_first_of(".eE") == std::string_view::npos) {
                    out.append(".0");
                }
            } else if constexpr (std::same_as<T, std::string>) {
                append_escaped(out, val);
            } else if constexpr (std::same_as<T, Array>) {
                if (val.empty()) {
                    out.append("[]");
                    return;
                }
                out.push_back('[');
                const bool pretty = indent >= 0;
                const std::size_t step = pretty ? static_cast<std::size_t>(indent) : 0;
                for (std::size_t i = 0; i < val.size(); ++i) {
                    if (i > 0) {
                        out.push_back(',');
                    }
                    if (pretty) {
                        out.push_back('\n');
                        out.append((depth + 1) * step, ' ');
                    }
                    dump_impl(val[i], out, indent, depth + 1);
                }
                if (pretty) {
                    out.push_back('\n');
                    out.append(depth * step, ' ');
                }
                out.push_back(']');
            } else if constexpr (std::same_as<T, Object>) {
                if (val.empty()) {
                    out.append("{}");
                    return;
                }
                out.push_back('{');
                const bool pretty = indent >= 0;
                const std::size_t step = pretty ? static_cast<std::size_t>(indent) : 0;
                for (std::size_t i = 0; i < val.size(); ++i) {
                    if (i > 0) {
                        out.push_back(',');
                    }
                    if (pretty) {
                        out.push_back('\n');
                        out.append((depth + 1) * step, ' ');
                    }
                    append_escaped(out, val[i].first);
                    out.push_back(':');
                    if (pretty) {
                        out.push_back(' ');
                    }
                    dump_impl(val[i].second, out, indent, depth + 1);
                }
                if (pretty) {
                    out.push_back('\n');
                    out.append(depth * step, ' ');
                }
                out.push_back('}');
            }
        },
        v.data);
}

class Parser {
public:
    explicit constexpr Parser(std::string_view input) noexcept : in_(input) {}

    [[nodiscard]] std::expected<Value, std::string> parse_root() {
        skip_ws();
        if (pos_ >= in_.size()) {
            return std::unexpected(err("unexpected end of input", pos_));
        }
        auto val = parse_value(0);
        if (!val) {
            return val;
        }
        skip_ws();
        if (pos_ != in_.size()) {
            return std::unexpected(err("trailing characters after JSON value", pos_));
        }
        return val;
    }

private:
    std::string_view in_;
    std::size_t pos_ = 0;

    [[nodiscard]] std::string err(std::string_view msg, std::size_t offset) const {
        return std::format("{} at byte {}", msg, offset);
    }

    void skip_ws() noexcept {
        while (pos_ < in_.size() && is_ws(in_[pos_])) {
            ++pos_;
        }
    }

    [[nodiscard]] std::expected<std::uint32_t, std::string> parse_hex4() {
        if (pos_ + 4 > in_.size()) {
            return std::unexpected(err("incomplete \\uXXXX escape", pos_));
        }
        std::uint32_t code = 0;
        for (int i = 0; i < 4; ++i) {
            const auto d = hex_val(in_[pos_ + i]);
            if (!d) {
                return std::unexpected(err("invalid hex digit in \\uXXXX escape", pos_ + i));
            }
            code = (code << 4) | *d;
        }
        pos_ += 4;
        return code;
    }

    [[nodiscard]] std::expected<std::string, std::string> parse_string()
        pre(pos_ < in_.size() && in_[pos_] == '"')
    {
        ++pos_; // skip opening '"'
        std::string out;
        std::size_t chunk_start = pos_;

        while (pos_ < in_.size()) {
            const char ch = in_[pos_];
            if (ch == '"') {
                out.append(in_.substr(chunk_start, pos_ - chunk_start));
                ++pos_;
                return out;
            }
            if (static_cast<unsigned char>(ch) < 0x20u) {
                return std::unexpected(err("unescaped control character in string", pos_));
            }
            if (ch == '\\') {
                out.append(in_.substr(chunk_start, pos_ - chunk_start));
                ++pos_;
                if (pos_ >= in_.size()) {
                    return std::unexpected(err("unterminated escape sequence", pos_));
                }
                const char esc = in_[pos_++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        const std::size_t u_pos = pos_ - 2;
                        auto u1 = parse_hex4();
                        if (!u1) {
                            return std::unexpected(std::move(u1.error()));
                        }
                        if (*u1 >= 0xD800u && *u1 <= 0xDBFFu) {
                            if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') {
                                return std::unexpected(err("unpaired UTF-16 high surrogate", u_pos));
                            }
                            pos_ += 2;
                            auto u2 = parse_hex4();
                            if (!u2) {
                                return std::unexpected(std::move(u2.error()));
                            }
                            if (*u2 < 0xDC00u || *u2 > 0xDFFFu) {
                                return std::unexpected(err("invalid UTF-16 low surrogate", pos_ - 4));
                            }
                            const std::uint32_t cp =
                                0x10000u + (((*u1 - 0xD800u) << 10) | (*u2 - 0xDC00u));
                            append_utf8(out, cp);
                        } else if (*u1 >= 0xDC00u && *u1 <= 0xDFFFu) {
                            return std::unexpected(err("unpaired UTF-16 low surrogate", u_pos));
                        } else {
                            append_utf8(out, *u1);
                        }
                        break;
                    }
                    default:
                        return std::unexpected(err("invalid escape sequence", pos_ - 1));
                }
                chunk_start = pos_;
                continue;
            }
            ++pos_;
        }
        return std::unexpected(err("unterminated string", pos_));
    }

    [[nodiscard]] std::expected<Value, std::string> parse_number()
        pre(pos_ < in_.size())
    {
        const std::size_t start = pos_;
        if (in_[pos_] == '-') {
            ++pos_;
            if (pos_ >= in_.size()) {
                return std::unexpected(err("unexpected end of number", pos_));
            }
        }

        if (in_[pos_] == '0') {
            ++pos_;
            if (pos_ < in_.size() && is_digit(in_[pos_])) {
                return std::unexpected(err("leading zero in number", pos_));
            }
        } else if (in_[pos_] >= '1' && in_[pos_] <= '9') {
            ++pos_;
            while (pos_ < in_.size() && is_digit(in_[pos_])) {
                ++pos_;
            }
        } else {
            return std::unexpected(err("invalid number", pos_));
        }

        bool is_float = false;
        if (pos_ < in_.size() && in_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= in_.size() || !is_digit(in_[pos_])) {
                return std::unexpected(err("expected digit after decimal point", pos_));
            }
            while (pos_ < in_.size() && is_digit(in_[pos_])) {
                ++pos_;
            }
        }

        if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= in_.size() || !is_digit(in_[pos_])) {
                return std::unexpected(err("expected digit in exponent", pos_));
            }
            while (pos_ < in_.size() && is_digit(in_[pos_])) {
                ++pos_;
            }
        }

        const char* first = in_.data() + start;
        const char* last = in_.data() + pos_;

        if (!is_float) {
            std::int64_t iv = 0;
            auto [ptr, ec] = std::from_chars(first, last, iv);
            if (ec == std::errc{} && ptr == last) {
                return Value{iv};
            }
            if (ec != std::errc::result_out_of_range) {
                return std::unexpected(err("invalid integer", start));
            }
        }

        double dv = 0.0;
        auto [ptr, ec] = std::from_chars(first, last, dv);
        if (ec == std::errc{} && ptr == last && std::isfinite(dv)) {
            return Value{dv};
        }
        return std::unexpected(err("number out of range", start));
    }

    [[nodiscard]] std::expected<Value, std::string> parse_literal(
        std::string_view lit, Value val)
    {
        if (!in_.substr(pos_).starts_with(lit)) {
            return std::unexpected(err("invalid literal", pos_));
        }
        pos_ += lit.size();
        return val;
    }

    [[nodiscard]] std::expected<Value, std::string> parse_array(std::size_t depth)
        pre(pos_ < in_.size() && in_[pos_] == '[')
        pre(depth <= MAX_DEPTH)
    {
        ++pos_; // skip '['
        skip_ws();

        Array arr;
        if (pos_ < in_.size() && in_[pos_] == ']') {
            ++pos_;
            return Value{std::move(arr)};
        }

        while (true) {
            if (pos_ >= in_.size()) {
                return std::unexpected(err("unterminated array", pos_));
            }
            auto elem = parse_value(depth);
            if (!elem) {
                return std::unexpected(std::move(elem.error()));
            }
            arr.push_back(std::move(*elem));

            skip_ws();
            if (pos_ >= in_.size()) {
                return std::unexpected(err("unterminated array", pos_));
            }
            if (in_[pos_] == ']') {
                ++pos_;
                return Value{std::move(arr)};
            }
            if (in_[pos_] != ',') {
                return std::unexpected(err("expected ',' or ']' in array", pos_));
            }
            ++pos_;
            skip_ws();
        }
    }

    [[nodiscard]] std::expected<Value, std::string> parse_object(std::size_t depth)
        pre(pos_ < in_.size() && in_[pos_] == '{')
        pre(depth <= MAX_DEPTH)
    {
        ++pos_; // skip '{'
        skip_ws();

        Object obj;
        if (pos_ < in_.size() && in_[pos_] == '}') {
            ++pos_;
            return Value{std::move(obj)};
        }

        while (true) {
            if (pos_ >= in_.size() || in_[pos_] != '"') {
                return std::unexpected(err("expected string key in object", pos_));
            }
            auto key = parse_string();
            if (!key) {
                return std::unexpected(std::move(key.error()));
            }

            skip_ws();
            if (pos_ >= in_.size() || in_[pos_] != ':') {
                return std::unexpected(err("expected ':' after object key", pos_));
            }
            ++pos_;
            skip_ws();

            if (pos_ >= in_.size()) {
                return std::unexpected(err("expected value in object", pos_));
            }
            auto val = parse_value(depth);
            if (!val) {
                return std::unexpected(std::move(val.error()));
            }
            obj.emplace_back(std::move(*key), std::move(*val));

            skip_ws();
            if (pos_ >= in_.size()) {
                return std::unexpected(err("unterminated object", pos_));
            }
            if (in_[pos_] == '}') {
                ++pos_;
                return Value{std::move(obj)};
            }
            if (in_[pos_] != ',') {
                return std::unexpected(err("expected ',' or '}' in object", pos_));
            }
            ++pos_;
            skip_ws();
        }
    }

    [[nodiscard]] std::expected<Value, std::string> parse_value(std::size_t depth)
        pre(depth <= MAX_DEPTH)
    {
        if (pos_ >= in_.size()) {
            return std::unexpected(err("unexpected end of input", pos_));
        }
        switch (in_[pos_]) {
            case 'n': return parse_literal("null", Value{nullptr});
            case 't': return parse_literal("true", Value{true});
            case 'f': return parse_literal("false", Value{false});
            case '"': {
                auto s = parse_string();
                if (!s) {
                    return std::unexpected(std::move(s.error()));
                }
                return Value{std::move(*s)};
            }
            case '[':
                if (depth >= MAX_DEPTH) {
                    return std::unexpected(err("maximum nesting depth exceeded", pos_));
                }
                return parse_array(depth + 1);
            case '{':
                if (depth >= MAX_DEPTH) {
                    return std::unexpected(err("maximum nesting depth exceeded", pos_));
                }
                return parse_object(depth + 1);
            default:
                if (in_[pos_] == '-' || is_digit(in_[pos_])) {
                    return parse_number();
                }
                return std::unexpected(err("unexpected character", pos_));
        }
    }
};

} // namespace

std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    append_escaped(out, s);
    return out;
}

std::string dump(const Value& v, int indent) {
    std::string out;
    dump_impl(v, out, indent, 0);
    return out;
}

std::expected<Value, std::string> parse(std::string_view input) {
    Parser p{input};
    return p.parse_root();
}

} // namespace json
