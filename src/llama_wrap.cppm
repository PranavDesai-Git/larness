module;

#include "llama.h"
#include "ggml.h"

export module llama_wrap;

import std;

export namespace lw {

using Token = llama_token;
using Pos = llama_pos;
using SeqId = llama_seq_id;

/// Process-wide RAII guard for llama.cpp backend initialization and log filtering.
struct BackendGuard {
    BackendGuard() noexcept {
        llama_log_set(log_callback, nullptr);
        llama_backend_init();
    }

    ~BackendGuard() {
        llama_backend_free();
    }

    BackendGuard(const BackendGuard&) = delete;
    BackendGuard& operator=(const BackendGuard&) = delete;

private:
    static void log_callback(ggml_log_level level, const char* text, void* /*user_data*/) noexcept {
        if (level == GGML_LOG_LEVEL_ERROR && text != nullptr) {
            std::fputs(text, stderr);
        }
    }
};

/// Move-only RAII wrapper around `llama_model*`.
struct Model {
    Model() noexcept = default;

    /// Loads a GGUF model from `path` with `n_gpu_layers` offloaded layers.
    static std::expected<Model, std::string> load(std::string_view path, std::int32_t n_gpu_layers) {
        if (path.empty()) {
            return std::unexpected("Model path is empty");
        }
        auto params = llama_model_default_params();
        params.n_gpu_layers = n_gpu_layers;

        std::string path_str(path);
        llama_model* raw_model = llama_model_load_from_file(path_str.c_str(), params);
        if (raw_model == nullptr) {
            return std::unexpected(std::format("Failed to load llama model from '{}'", path));
        }
        return Model(raw_model);
    }

    const llama_vocab* vocab() const pre(raw() != nullptr) {
        return llama_model_get_vocab(ptr_.get());
    }

    std::string_view chat_template(const char* name = nullptr) const pre(raw() != nullptr) {
        const char* tmpl = llama_model_chat_template(ptr_.get(), name);
        return tmpl != nullptr ? std::string_view(tmpl) : std::string_view{};
    }

    std::string desc() const pre(raw() != nullptr) {
        std::string buf(256, '\0');
        std::int32_t n = llama_model_desc(ptr_.get(), buf.data(), buf.size());
        if (n < 0) {
            return {};
        }
        if (static_cast<std::size_t>(n) >= buf.size()) {
            buf.resize(static_cast<std::size_t>(n) + 1);
            n = llama_model_desc(ptr_.get(), buf.data(), buf.size());
            if (n < 0) {
                return {};
            }
        }
        buf.resize(static_cast<std::size_t>(n));
        return buf;
    }

    std::uint64_t size_bytes() const pre(raw() != nullptr) {
        return llama_model_size(ptr_.get());
    }

    llama_model* raw() const noexcept {
        return ptr_.get();
    }

private:
    struct Deleter {
        void operator()(llama_model* m) const noexcept {
            if (m != nullptr) {
                llama_model_free(m);
            }
        }
    };

    explicit Model(llama_model* m) noexcept : ptr_(m) {}

    std::unique_ptr<llama_model, Deleter> ptr_;
};

/// Move-only RAII wrapper around `llama_context*` and its reusable `llama_batch_ext*`.
struct Context {
    Context() noexcept = default;

    /// Creates an inference context with Q8_0 KV cache and Flash Attention enabled.
    static std::expected<Context, std::string> create(
        const Model& model,
        std::uint32_t n_ctx,
        std::uint32_t n_batch,
        std::int32_t n_threads,
        std::int32_t n_threads_batch)
        pre(model.raw() != nullptr)
        pre(n_batch > 0)
        pre(n_threads > 0)
        pre(n_threads_batch > 0)
    {
        auto params = llama_context_default_params();
        params.n_ctx = n_ctx;
        params.n_batch = n_batch;
        params.n_threads = n_threads;
        params.n_threads_batch = n_threads_batch;
        params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_ENABLED;
        params.type_k = GGML_TYPE_Q8_0;
        params.type_v = GGML_TYPE_Q8_0;
        params.no_perf = true;

        llama_context* raw_ctx = llama_init_from_model(model.raw(), params);
        if (raw_ctx == nullptr) {
            return std::unexpected("Failed to create llama_context");
        }
        std::unique_ptr<llama_context, CtxDeleter> ctx_guard(raw_ctx);

        llama_batch_ext* raw_batch = llama_batch_ext_init(raw_ctx);
        if (raw_batch == nullptr) {
            return std::unexpected("Failed to initialize llama_batch_ext");
        }
        std::unique_ptr<llama_batch_ext, BatchDeleter> batch_guard(raw_batch);

        return Context(std::move(ctx_guard), std::move(batch_guard));
    }

    void clear_memory() pre(raw() != nullptr) {
        llama_memory_clear(llama_get_memory(ctx_.get()), true);
    }

    Pos pos_max(SeqId seq = 0) const pre(raw() != nullptr) {
        return llama_memory_seq_pos_max(llama_get_memory(ctx_.get()), seq);
    }

    bool rm_from(Pos p0, SeqId seq = 0) pre(raw() != nullptr) {
        return llama_memory_seq_rm(llama_get_memory(ctx_.get()), seq, p0, -1);
    }

    std::uint32_t n_ctx() const pre(raw() != nullptr) {
        return llama_n_ctx(ctx_.get());
    }

    std::uint32_t n_batch() const pre(raw() != nullptr) {
        return llama_n_batch(ctx_.get());
    }

    /// Evaluates `tokens` starting at `start_pos`, chunking by `n_batch()` automatically.
    std::expected<void, std::string> eval_tokens(
        std::span<const Token> tokens,
        Pos start_pos,
        bool output_last_logits)
        pre(raw() != nullptr)
        pre(start_pos >= 0)
    {
        if (tokens.empty()) {
            return {};
        }

        const std::uint32_t batch_cap = n_batch();
        if (batch_cap == 0) {
            return std::unexpected("Context n_batch is 0");
        }

        const std::size_t total = tokens.size();
        for (std::size_t offset = 0; offset < total; offset += batch_cap) {
            const std::size_t chunk_len = std::min<std::size_t>(batch_cap, total - offset);
            llama_batch_ext_clear(batch_.get());

            for (std::size_t j = 0; j < chunk_len; ++j) {
                const std::size_t global_idx = offset + j;
                const std::int32_t idx = llama_batch_ext_add_token(batch_.get(), 0, tokens[global_idx]);
                if (idx < 0) {
                    return std::unexpected(std::format(
                        "llama_batch_ext_add_token failed at token {} (code {})", global_idx, idx));
                }

                const Pos pos = start_pos + static_cast<Pos>(global_idx);
                if (!llama_batch_ext_set_pos(batch_.get(), idx, &pos)) {
                    return std::unexpected(std::format(
                        "llama_batch_ext_set_pos failed at batch index {}", idx));
                }

                if (output_last_logits && global_idx == total - 1) {
                    if (!llama_batch_ext_set_output_logits(batch_.get(), idx, true)) {
                        return std::unexpected(std::format(
                            "llama_batch_ext_set_output_logits failed at batch index {}", idx));
                    }
                }
            }

            const std::int32_t rc = llama_process(ctx_.get(), LLAMA_PROCESS_TYPE_DECODE, batch_.get());
            if (rc != 0) {
                if (rc == 1) {
                    return std::unexpected("KV cache full: could not find slot for batch");
                }
                if (rc == 2) {
                    return std::unexpected("Inference aborted");
                }
                return std::unexpected(std::format("llama_process(DECODE) failed with code {}", rc));
            }
        }
        return {};
    }

    void set_abort_callback(bool (*cb)(void*), void* user_data) pre(raw() != nullptr) {
        llama_set_abort_callback(ctx_.get(), cb, user_data);
    }

    [[nodiscard]] std::expected<std::size_t, std::string> save_seq_state(
        std::string_view filepath,
        std::span<const Token> tokens,
        SeqId seq = 0) const pre(raw() != nullptr)
    {
        std::string path_str(filepath);
        const std::size_t bytes_written = llama_state_seq_save_file(
            ctx_.get(), path_str.c_str(), seq, tokens.data(), tokens.size());
        if (bytes_written == 0) {
            return std::unexpected(std::format("llama_state_seq_save_file failed for '{}'", filepath));
        }
        return bytes_written;
    }

    [[nodiscard]] std::expected<std::vector<Token>, std::string> load_seq_state(
        std::string_view filepath,
        SeqId seq = 0) pre(raw() != nullptr)
    {
        std::string path_str(filepath);
        std::vector<Token> tokens(n_ctx());
        std::size_t n_loaded = 0;
        const std::size_t bytes_read = llama_state_seq_load_file(
            ctx_.get(), path_str.c_str(), seq, tokens.data(), tokens.size(), &n_loaded);
        if (bytes_read == 0 || n_loaded > tokens.size()) {
            return std::unexpected(std::format("llama_state_seq_load_file failed for '{}'", filepath));
        }
        tokens.resize(n_loaded);
        return tokens;
    }

    llama_context* raw() const noexcept {
        return ctx_.get();
    }

private:
    struct CtxDeleter {
        void operator()(llama_context* c) const noexcept {
            if (c != nullptr) {
                llama_free(c);
            }
        }
    };

    struct BatchDeleter {
        void operator()(llama_batch_ext* b) const noexcept {
            if (b != nullptr) {
                llama_batch_ext_free(b);
            }
        }
    };

    Context(
        std::unique_ptr<llama_context, CtxDeleter> ctx,
        std::unique_ptr<llama_batch_ext, BatchDeleter> batch) noexcept
        : ctx_(std::move(ctx)), batch_(std::move(batch)) {}

    // Declared before batch_ so batch_ is freed before ctx_.
    std::unique_ptr<llama_context, CtxDeleter> ctx_;
    std::unique_ptr<llama_batch_ext, BatchDeleter> batch_;
};

/// Move-only RAII wrapper around a `llama_sampler*` chain.
struct Sampler {
    Sampler() noexcept = default;

    /// Builds a sampler chain: optional repeat penalty -> top_k -> min_p -> temp -> dist.
    static Sampler create(float temp, float min_p, std::int32_t top_k, float repeat_penalty)
        pre(temp >= 0.0f)
        pre(min_p >= 0.0f && min_p <= 1.0f)
        pre(top_k >= 0)
        pre(repeat_penalty > 0.0f)
    {
        auto sparams = llama_sampler_chain_default_params();
        sparams.no_perf = true;
        llama_sampler* chain = llama_sampler_chain_init(sparams);

        if (repeat_penalty > 1.0f) {
            llama_sampler_chain_add(
                chain, llama_sampler_init_penalties(0, 64, repeat_penalty, 0.0f, 0.0f));
        }
        llama_sampler_chain_add(chain, llama_sampler_init_top_k(top_k));
        llama_sampler_chain_add(chain, llama_sampler_init_min_p(min_p, 1));
        llama_sampler_chain_add(chain, llama_sampler_init_temp(temp));
        llama_sampler_chain_add(chain, llama_sampler_init_dist(LLAMA_DEFAULT_SEED));
        return Sampler(chain);
    }

    Token sample(const Context& ctx, std::int32_t idx = -1)
        pre(raw() != nullptr)
        pre(ctx.raw() != nullptr)
    {
        return llama_sampler_sample(ptr_.get(), ctx.raw(), idx);
    }

    void reset() pre(raw() != nullptr) {
        llama_sampler_reset(ptr_.get());
    }

    llama_sampler* raw() const noexcept {
        return ptr_.get();
    }

private:
    struct Deleter {
        void operator()(llama_sampler* s) const noexcept {
            if (s != nullptr) {
                llama_sampler_free(s);
            }
        }
    };

    explicit Sampler(llama_sampler* s) noexcept : ptr_(s) {}

    std::unique_ptr<llama_sampler, Deleter> ptr_;
};

/// Tokenizes `text` using the model's vocabulary.
std::expected<std::vector<Token>, std::string> tokenize(
    const Model& model,
    std::string_view text,
    bool add_special,
    bool parse_special)
    pre(model.raw() != nullptr)
{
    constexpr std::size_t max_len = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
    if (text.size() > max_len) {
        return std::unexpected("Input text exceeds int32_t length limit");
    }

    const llama_vocab* vocab = model.vocab();
    const char* text_ptr = text.empty() ? "" : text.data();
    const auto text_len = static_cast<std::int32_t>(text.size());

    std::vector<Token> tokens(std::min(text.size() + 8, max_len));
    std::int32_t n = llama_tokenize(
        vocab, text_ptr, text_len, tokens.data(),
        static_cast<std::int32_t>(tokens.size()), add_special, parse_special);

    if (n == std::numeric_limits<std::int32_t>::min()) {
        return std::unexpected("Tokenization overflow: result exceeds int32_t limit");
    }
    if (n < 0) {
        tokens.resize(static_cast<std::size_t>(-n));
        n = llama_tokenize(
            vocab, text_ptr, text_len, tokens.data(),
            static_cast<std::int32_t>(tokens.size()), add_special, parse_special);
        if (n < 0) {
            return std::unexpected("llama_tokenize failed");
        }
    }

    tokens.resize(static_cast<std::size_t>(n));
    return tokens;
}

/// Converts a single token ID into its UTF-8 piece representation.
std::string token_to_piece(const Model& model, Token tok, bool special = false)
    pre(model.raw() != nullptr)
{
    if (tok < 0) {
        return {};
    }

    const llama_vocab* vocab = model.vocab();
    std::string piece(32, '\0');
    std::int32_t n = llama_token_to_piece(
        vocab, tok, piece.data(), static_cast<std::int32_t>(piece.size()), 0, special);

    if (n < 0) {
        piece.resize(static_cast<std::size_t>(-n));
        n = llama_token_to_piece(
            vocab, tok, piece.data(), static_cast<std::int32_t>(piece.size()), 0, special);
        if (n < 0) {
            return {};
        }
    }

    piece.resize(static_cast<std::size_t>(n));
    return piece;
}

/// Returns true if `tok` is an end-of-generation token in `model`'s vocabulary.
bool is_eog(const Model& model, Token tok) pre(model.raw() != nullptr) {
    if (tok < 0) {
        return false;
    }
    return llama_vocab_is_eog(model.vocab(), tok);
}

struct ChatMessage {
    std::string_view role;
    std::string_view content;
};

/// Formats `msgs` using `tmpl` (falls back to llama.cpp default when `tmpl` is empty).
std::expected<std::string, std::string> apply_chat_template(
    std::string_view tmpl,
    std::span<const ChatMessage> msgs,
    bool add_assistant)
{
    struct OwnedMsg {
        std::string role;
        std::string content;
    };

    std::vector<OwnedMsg> owned;
    owned.reserve(msgs.size());
    std::vector<llama_chat_message> c_msgs;
    c_msgs.reserve(msgs.size());

    std::size_t est_bytes = 256;
    for (const auto& m : msgs) {
        est_bytes += 2 * (m.role.size() + m.content.size() + 32);
        owned.push_back({std::string(m.role), std::string(m.content)});
        c_msgs.push_back({owned.back().role.c_str(), owned.back().content.c_str()});
    }

    std::string tmpl_str(tmpl);
    const char* tmpl_ptr = tmpl.empty() ? nullptr : tmpl_str.c_str();

    std::string formatted(est_bytes, '\0');
    std::int32_t n = llama_chat_apply_template(
        tmpl_ptr, c_msgs.data(), c_msgs.size(), add_assistant,
        formatted.data(), static_cast<std::int32_t>(formatted.size()));

    if (n < 0) {
        return std::unexpected("llama_chat_apply_template failed: unsupported or invalid template");
    }

    if (static_cast<std::size_t>(n) > formatted.size()) {
        formatted.resize(static_cast<std::size_t>(n) + 1);
        n = llama_chat_apply_template(
            tmpl_ptr, c_msgs.data(), c_msgs.size(), add_assistant,
            formatted.data(), static_cast<std::int32_t>(formatted.size()));
        if (n < 0) {
            return std::unexpected("llama_chat_apply_template failed on retry");
        }
    }

    formatted.resize(static_cast<std::size_t>(n));
    return formatted;
}

} // namespace lw
