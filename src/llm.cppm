export module llm;

import std;
import config;
import sys;
import llama_wrap;

namespace {

struct AbortState {
    std::stop_token stoken;
};

bool check_abort(void* user_data) noexcept {
    const auto* state = static_cast<const AbortState*>(user_data);
    return sys::sigint_requested() || (state != nullptr && state->stoken.stop_requested());
}

struct AbortCallbackGuard {
    lw::Context* ctx = nullptr;

    ~AbortCallbackGuard() {
        if (ctx != nullptr && ctx->raw() != nullptr) {
            ctx->set_abort_callback(nullptr, nullptr);
        }
    }
};

} // namespace

export namespace llm {

/// Single chat turn message with role ("system", "user", "assistant", etc.) and content.
struct Message {
    std::string role;
    std::string content;
};

/// Saved session state for single-context call-stack frame push/pop.
struct SessionFrame {
    std::vector<Message> history;
    std::vector<lw::Token> cached_tokens;
    std::filesystem::path kv_path;
};

/// Owns the llama.cpp backend lifetime and a loaded GGUF model.
class Engine {
public:
    Engine() noexcept = default;
    Engine(Engine&&) noexcept = default;
    Engine& operator=(Engine&&) noexcept = default;
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    /// Initializes the llama backend and loads a GGUF model from `model_path`.
    static std::expected<Engine, std::string> load(
        std::string_view model_path = cfg::MODEL_PATH,
        std::int32_t n_gpu_layers = cfg::N_GPU_LAYERS)
    {
        auto backend = std::make_unique<lw::BackendGuard>();
        auto model_res = lw::Model::load(model_path, n_gpu_layers);
        if (!model_res) {
            return std::unexpected(std::move(model_res.error()));
        }
        return Engine(std::move(backend), std::move(*model_res));
    }

    const lw::Model& model() const pre(model_.raw() != nullptr) {
        return model_;
    }

    std::string model_info() const pre(model_.raw() != nullptr) {
        std::string desc = model_.desc();
        if (desc.empty()) {
            desc = "unknown";
        }
        const double size_gib = static_cast<double>(model_.size_bytes()) / (1024.0 * 1024.0 * 1024.0);
        return std::format("{} ({:.2f} GiB)", desc, size_gib);
    }

private:
    Engine(std::unique_ptr<lw::BackendGuard> backend, lw::Model model) noexcept
        : backend_(std::move(backend)), model_(std::move(model)) {}

    // Declared before model_ so model_ is freed before backend_.
    std::unique_ptr<lw::BackendGuard> backend_;
    lw::Model model_;
};

/// Stateful conversation session managing KV cache prefix reuse, trimming, and token generation.
class Session {
public:
    Session() noexcept = default;
    Session(Session&&) noexcept = default;
    Session& operator=(Session&&) noexcept = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    /// Creates a new inference session borrowing `engine.model()`.
    static std::expected<Session, std::string> create(
        const Engine& engine,
        std::uint32_t n_ctx = cfg::N_CTX)
        pre(n_ctx > 0)
    {
        if (engine.model().raw() == nullptr) {
            return std::unexpected("Engine has no loaded model");
        }

        const std::uint32_t n_batch = std::min(n_ctx, cfg::N_BATCH);
        auto ctx_res = lw::Context::create(
            engine.model(), n_ctx, n_batch, cfg::N_THREADS, cfg::N_THREADS_BATCH);
        if (!ctx_res) {
            return std::unexpected(std::move(ctx_res.error()));
        }

        auto sampler = lw::Sampler::create(
            cfg::TEMP, cfg::MIN_P, cfg::TOP_K, cfg::REPEAT_PENALTY);

        return Session(&engine.model(), std::move(*ctx_res), std::move(sampler));
    }

    /// Sets or replaces the leading system prompt, or inserts one at the front if absent.
    void set_system_prompt(std::string sys_prompt) {
        if (!history_.empty() && history_.front().role == "system") {
            history_.front().content = std::move(sys_prompt);
        } else {
            history_.insert(history_.begin(), Message{"system", std::move(sys_prompt)});
        }
    }

    void append_message(std::string role, std::string content) pre(!role.empty()) {
        history_.push_back(Message{std::move(role), std::move(content)});
    }

    /// Clears all non-system messages and resets KV memory, cached tokens, and sampler state.
    void clear_history_keep_system()
        pre(ctx_.raw() != nullptr)
        pre(sampler_.raw() != nullptr)
    {
        if (!history_.empty() && history_.front().role == "system") {
            history_.resize(1);
        } else {
            history_.clear();
        }
        ctx_.clear_memory();
        cached_tokens_.clear();
        sampler_.reset();
    }

    /// Saves history and KV state to a frame (persisting KV to `kv_path` when non-empty) and resets the session.
    [[nodiscard]] std::expected<SessionFrame, std::string> push_frame(
        const std::filesystem::path& kv_path)
    {
        if (ctx_.raw() == nullptr || sampler_.raw() == nullptr) {
            return std::unexpected("Session is not initialized");
        }

        SessionFrame frame;
        frame.history = std::move(history_);
        frame.cached_tokens = std::move(cached_tokens_);

        if (!frame.cached_tokens.empty() && !kv_path.empty()) {
            std::error_code ec;
            if (const auto parent = kv_path.parent_path(); !parent.empty()) {
                std::filesystem::create_directories(parent, ec);
            }
            if (auto saved = ctx_.save_seq_state(kv_path.string(), frame.cached_tokens); saved) {
                frame.kv_path = kv_path;
            }
        }

        history_.clear();
        cached_tokens_.clear();
        ctx_.clear_memory();
        sampler_.reset();
        return frame;
    }

    /// Restores a previously pushed frame, falling back cleanly to re-prefill if KV restoration fails.
    void pop_frame(SessionFrame frame)
        pre(ctx_.raw() != nullptr)
        pre(sampler_.raw() != nullptr)
    {
        ctx_.clear_memory();
        sampler_.reset();
        history_ = std::move(frame.history);
        cached_tokens_.clear();

        if (!frame.kv_path.empty()) {
            std::error_code ec;
            if (std::filesystem::exists(frame.kv_path, ec)) {
                if (auto loaded = ctx_.load_seq_state(frame.kv_path.string())) {
                    cached_tokens_ = std::move(*loaded);
                } else {
                    ctx_.clear_memory();
                }
            }
            std::filesystem::remove(frame.kv_path, ec);
        }
    }

    const std::vector<Message>& history() const noexcept {
        return history_;
    }

    std::uint32_t n_ctx() const pre(ctx_.raw() != nullptr) {
        return ctx_.n_ctx();
    }

    lw::Pos kv_used() const pre(ctx_.raw() != nullptr) {
        const lw::Pos pmax = ctx_.pos_max();
        return pmax < 0 ? lw::Pos{0} : pmax + 1;
    }

    [[nodiscard]] std::size_t last_gen_tokens() const noexcept { return last_gen_tokens_; }
    [[nodiscard]] double last_tok_per_sec() const noexcept { return last_tok_per_sec_; }

    /// Generates the next assistant reply, streaming tokens via `on_token`, and appends it to history.
    std::expected<std::string, std::string> generate_reply(
        std::function_ref<void(std::string_view)> on_token,
        std::int32_t max_tokens = cfg::MAX_GEN_TOKENS,
        std::stop_token stoken = {})
        pre(model_ != nullptr)
        pre(ctx_.raw() != nullptr)
        pre(sampler_.raw() != nullptr)
        pre(max_tokens >= 0)
    {
        contract_assert(model_->raw() != nullptr);

        last_gen_tokens_ = 0;
        last_tok_per_sec_ = 0.0;

        std::string formatted = format_messages(*model_, history_);
        auto tok_res = lw::tokenize(*model_, formatted, true, true);
        if (!tok_res) {
            return std::unexpected(std::move(tok_res.error()));
        }
        std::vector<lw::Token> prompt_tokens = std::move(*tok_res);

        // Trim oldest non-system message pairs when approaching context capacity.
        const std::uint32_t ctx_cap = ctx_.n_ctx();
        if (prompt_tokens.size() + 128 > ctx_cap) {
            const std::size_t target_tokens = (static_cast<std::size_t>(ctx_cap) * 3) / 4;
            const std::size_t min_keep = (!history_.empty() && history_.front().role == "system") ? 2 : 1;
            const std::size_t drop_idx = min_keep - 1;

            while (prompt_tokens.size() > target_tokens && history_.size() > min_keep) {
                const std::size_t non_sys_count = history_.size() - drop_idx;
                const std::size_t drop_count = non_sys_count >= 3 ? 2 : 1;
                history_.erase(
                    history_.begin() + static_cast<std::ptrdiff_t>(drop_idx),
                    history_.begin() + static_cast<std::ptrdiff_t>(drop_idx + drop_count));

                formatted = format_messages(*model_, history_);
                tok_res = lw::tokenize(*model_, formatted, true, true);
                if (!tok_res) {
                    return std::unexpected(std::move(tok_res.error()));
                }
                prompt_tokens = std::move(*tok_res);
            }
        }

        if (prompt_tokens.empty()) {
            return std::unexpected("Prompt tokenized to 0 tokens");
        }
        if (ctx_cap <= 2 || prompt_tokens.size() >= ctx_cap - 2) {
            return std::unexpected(std::format(
                "Prompt exceeds context window ({} tokens, n_ctx={})",
                prompt_tokens.size(), ctx_cap));
        }

        // Reuse longest common KV prefix with cached_tokens_.
        std::size_t lcp = 0;
        const std::size_t min_len = std::min(cached_tokens_.size(), prompt_tokens.size());
        while (lcp < min_len && cached_tokens_[lcp] == prompt_tokens[lcp]) {
            ++lcp;
        }
        if (lcp == prompt_tokens.size() && lcp > 0) {
            --lcp;
        }

        if (lcp < cached_tokens_.size()) {
            if (lcp == 0) {
                ctx_.clear_memory();
            } else if (!ctx_.rm_from(static_cast<lw::Pos>(lcp))) {
                ctx_.clear_memory();
                lcp = 0;
            }
            cached_tokens_.resize(lcp);
        }

        if (sys::sigint_requested() || stoken.stop_requested()) {
            return std::unexpected("Generation interrupted");
        }

        AbortState abort_state{stoken};
        ctx_.set_abort_callback(check_abort, &abort_state);
        AbortCallbackGuard abort_guard{&ctx_};

        const auto delta = std::span<const lw::Token>(prompt_tokens).subspan(lcp);
        if (auto eval_res = ctx_.eval_tokens(delta, static_cast<lw::Pos>(lcp), true); !eval_res) {
            if (lcp == 0 || !ctx_.rm_from(static_cast<lw::Pos>(lcp))) {
                ctx_.clear_memory();
                cached_tokens_.clear();
            } else {
                cached_tokens_.resize(lcp);
            }
            if (sys::sigint_requested() || stoken.stop_requested()) {
                return std::unexpected("Generation interrupted");
            }
            return std::unexpected(std::move(eval_res.error()));
        }
        cached_tokens_ = std::move(prompt_tokens);

        const auto gen_start = std::chrono::steady_clock::now();
        std::size_t gen_tokens = 0;

        std::string reply;
        lw::Pos cur_pos = static_cast<lw::Pos>(cached_tokens_.size());
        const lw::Pos max_pos = static_cast<lw::Pos>(ctx_cap - 2);
        bool interrupted = false;

        for (std::int32_t i = 0; i < max_tokens; ++i) {
            if (sys::sigint_requested() || stoken.stop_requested()) {
                interrupted = true;
                break;
            }
            if (cur_pos >= max_pos) {
                break;
            }

            const lw::Token tok = sampler_.sample(ctx_, -1);
            if (lw::is_eog(*model_, tok)) {
                break;
            }

            const std::string piece = lw::token_to_piece(*model_, tok, false);
            if (piece == "<|im_end|>" || piece == "<|eot_id|>") {
                break;
            }

            ++gen_tokens;

            if (!piece.empty()) {
                on_token(piece);
                reply += piece;
            }

            if (auto step_res = ctx_.eval_tokens(std::span<const lw::Token>(&tok, 1), cur_pos, true); !step_res) {
                if (ctx_.pos_max() >= cur_pos && !ctx_.rm_from(cur_pos)) {
                    ctx_.clear_memory();
                    cached_tokens_.clear();
                }
                if (sys::sigint_requested() || stoken.stop_requested()) {
                    interrupted = true;
                    break;
                }
                return std::unexpected(std::move(step_res.error()));
            }
            cached_tokens_.push_back(tok);
            ++cur_pos;
        }

        const auto gen_end = std::chrono::steady_clock::now();
        const double elapsed_sec = std::chrono::duration<double>(gen_end - gen_start).count();
        last_gen_tokens_ = gen_tokens;
        last_tok_per_sec_ = elapsed_sec > 1e-6 ? static_cast<double>(gen_tokens) / elapsed_sec : 0.0;

        if (interrupted) {
            if (reply.empty()) {
                return std::unexpected("Generation interrupted");
            }
            reply += "\n[interrupted]";
        }

        history_.push_back(Message{"assistant", reply});
        return reply;
    }

private:
    Session(const lw::Model* model, lw::Context ctx, lw::Sampler sampler) noexcept
        : model_(model), ctx_(std::move(ctx)), sampler_(std::move(sampler)) {}

    static std::string format_chatml(std::span<const Message> msgs) {
        std::string out;
        for (const auto& m : msgs) {
            out += "<|im_start|>";
            out += m.role;
            out.push_back('\n');
            out += m.content;
            out += "<|im_end|>\n";
        }
        out += "<|im_start|>assistant\n";
        return out;
    }

    static std::string format_messages(const lw::Model& model, std::span<const Message> msgs) {
        std::vector<lw::ChatMessage> c_msgs;
        c_msgs.reserve(msgs.size());
        for (const auto& m : msgs) {
            c_msgs.push_back(lw::ChatMessage{m.role, m.content});
        }
        if (auto formatted = lw::apply_chat_template(model.chat_template(), c_msgs, true)) {
            return std::move(*formatted);
        }
        return format_chatml(msgs);
    }

    const lw::Model* model_ = nullptr;
    lw::Context ctx_;
    lw::Sampler sampler_;
    std::vector<Message> history_;
    std::vector<lw::Token> cached_tokens_;
    std::size_t last_gen_tokens_{0};
    double last_tok_per_sec_{0.0};
};

} // namespace llm
