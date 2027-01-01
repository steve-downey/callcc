// call_cc.hpp                                                        -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// A C++26 std::execution sender adaptor implementing the one-shot fragment
// of Haskell's callCC (call-with-current-continuation), built directly on
// beman::execution.
//
// The model. Haskell defines, for ContT r m a = (a -> m r) -> m r,
//
//     callCC f = ContT $ \c -> runContT (f (\x -> ContT $ \_ -> c x)) c
//
// Read a sender as a ContT computation and a receiver as its continuation
// c, so that runContT m c is start(connect(m, c)). A receiver is a linear
// continuation: exactly one completion is called on it, exactly once. A
// Haskell continuation is an ordinary function and may be called any number
// of times. call_cc is therefore callCC with c used linearly:
//
//   - k(x) is the escape sender. Starting it sends x to c and abandons the
//     local continuation, the `\_ ->` above. Haskell drops an abandoned
//     continuation for the collector to find. A started operation cannot be
//     dropped, so the local receiver is completed with set_stopped, the rest
//     of the body is asked to stop, and c receives x once the body has
//     drained.
//   - c is completed exactly once, by the first escape or else by the body's
//     own completion.
//   - k has the dynamic extent of the block's operation. Starting an escape
//     after the body has completed is outside the model: in Haskell it would
//     run c a second time, and a receiver cannot be completed twice. It
//     is a hardened precondition of starting an escape that the block's
//     body has not yet completed. The check needs the block's operation
//     state, so it can be made only while that state is alive. Using k
//     after the operation state is destroyed is undefined.
//
// Within that fragment the callCC equations hold as written, and the test
// driver checks them.
//
// Running c more than once needs the continuation as a function that returns
// a sender, so that each call can be connected into a new operation state.
// That is the two-argument form, call_cc<V>(body, rest), described where it
// is defined below.
#ifndef INCLUDED_SMD_CALLCC_CALL_CC
#define INCLUDED_SMD_CALLCC_CALL_CC

#include <beman/execution/execution.hpp>
#include <beman/execution/stop_token.hpp>

#include <atomic>
#include <exception>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>

// A hardened precondition is checked in every build. Where the implementation
// has C++26 contracts it is a contract assertion, and the build chooses how a
// violation is handled. Elsewhere a violation calls std::terminate.
//
// The feature-test macro is not enough on its own. gcc 16 defines it in C++23
// mode under -fcontracts, where contract_assert is not a keyword, so the
// language version is tested too. gcc 16 in C++26 mode compiles a contract
// assertion with or without -fcontracts, and links the default violation
// handler only with it. A build that cannot pass -fcontracts to the link
// defines SMD_CALLCC_NO_CONTRACTS, and gets the std::terminate form.
#if !defined(SMD_CALLCC_NO_CONTRACTS) && defined(__cpp_contracts) &&           \
    __cpp_contracts >= 202502L && __cplusplus > 202302L
#define SMD_CALLCC_HARDENED_PRECONDITION(cond) contract_assert(cond)
#else
#define SMD_CALLCC_HARDENED_PRECONDITION(cond)                                 \
    ((cond) ? static_cast<void>(0) : ::std::terminate())
#endif

namespace smd {

namespace ex = ::beman::execution;

// callcc_detail — ADL-isolated home for the custom senders, receivers, and
// operation states so they never leak into beman::execution's namespace.
namespace callcc_detail {

// ---------------------------------------------------------------------------
// destroy_exactly -- ends the lifetime of an operation state that a block
// constructed in its own storage. The object is exactly a T, so the call is
// qualified, which makes it a non-virtual call. An operation state may have
// virtual functions and no virtual destructor, as a coroutine task's does,
// and clang warns about an unqualified call on one, even from inside
// std::destroy_at. MSVC has no such warning, and does not find a destructor
// named through an alias of a class template specialization.
// ---------------------------------------------------------------------------
template <class T>
void destroy_exactly(T &object) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
    object.~T();
#else
    object.T::~T();
#endif
}

// ---------------------------------------------------------------------------
// Escape sink — a tiny interface type-erased on ValueType only (not on the
// outer receiver). This lets escape_factory/escape_sender depend solely on
// ValueType, so call_cc_sender can name the inner sender type (and thus derive
// its completion signatures) without knowing the outer receiver.
// ---------------------------------------------------------------------------
template <class ValueType>
struct escape_sink {
    virtual void do_escape(ValueType) noexcept = 0;

  protected:
    ~escape_sink() = default;
};

// ---------------------------------------------------------------------------
// Shared state — the synchronization node of a call_cc block. Holds the outer
// receiver and an inplace_stop_source for downward cancellation. It does NOT
// complete the outer receiver on escape; instead an escape stashes its value
// here and requests stop, and the *inner operation's single completion* is the
// sole point that completes the outer receiver (drain-then-complete). This
// guarantees no inner work is still in flight when the outer completes.
// ---------------------------------------------------------------------------
template <class OuterReceiver, class ValueType>
struct call_cc_shared_state : escape_sink<ValueType> {
    OuterReceiver outer_receiver;
    ex::inplace_stop_source stop_source;
    std::atomic<bool> escape_claimed{false}; // one-shot winner latch
    std::atomic<bool> escaped{false};        // publishes escape_value
    std::atomic<bool> completed{false};      // the body has completed
    std::optional<ValueType> escape_value;

    explicit call_cc_shared_state(OuterReceiver &&rcvr)
        : outer_receiver(std::move(rcvr)) {}

    // Called (possibly from a worker thread) when an escape sender starts.
    void do_escape(ValueType v) noexcept override {
        SMD_CALLCC_HARDENED_PRECONDITION(
            !completed.load(std::memory_order_acquire));
        if (!escape_claimed.exchange(true, std::memory_order_acq_rel)) {
            escape_value.emplace(std::move(v));
            escaped.store(true, std::memory_order_release); // publish value
            stop_source.request_stop();                     // cancel siblings
        }
    }

    bool has_escaped() const noexcept {
        return escaped.load(std::memory_order_acquire);
    }
};

// ---------------------------------------------------------------------------
// Escape sender — the reified captured continuation. When started it stashes
// the escaped value into the sink and requests stop, then completes its OWN
// local receiver with set_stopped() so the enclosing graph cancels and drains.
// The escaped value is delivered to the outer receiver later, by the inner
// operation's single completion (see inner_receiver). Hence it advertises
// set_stopped_t().
// ---------------------------------------------------------------------------
template <class ValueType, class LocalReceiver>
struct escape_op_state {
    using operation_state_concept = ex::operation_state_tag;

    escape_sink<ValueType> *sink;
    ValueType value;
    LocalReceiver local_receiver;

    void start() & noexcept {
        sink->do_escape(std::move(value));
        ex::set_stopped(std::move(local_receiver));
    }
};

template <class ValueType>
struct escape_sender {
    using sender_concept = ex::sender_tag;

    escape_sink<ValueType> *sink;
    ValueType value;

    template <typename, typename... Env>
    static consteval auto get_completion_signatures() noexcept {
        return ex::completion_signatures<ex::set_stopped_t()>{};
    }

    template <ex::receiver LocalReceiver>
    auto connect(
        LocalReceiver rcvr) && -> escape_op_state<ValueType, LocalReceiver> {
        return {sink, std::move(value), std::move(rcvr)};
    }

    auto get_env() const noexcept -> ex::env<> { return {}; }
};

// ---------------------------------------------------------------------------
// Conditional escape sender -- Haskell's `when cond (k x)`. In Haskell k x
// has type ContT r m b for every b, so it unifies with any other branch. A
// C++ conditional needs both arms to be one sender type, so the test is
// folded into the sender: it escapes when the condition holds, and otherwise
// completes its local receiver with set_value(), the b = () instance.
// ---------------------------------------------------------------------------
template <class ValueType, class LocalReceiver>
struct escape_when_op_state {
    using operation_state_concept = ex::operation_state_tag;

    escape_sink<ValueType> *sink;
    bool condition;
    ValueType value;
    LocalReceiver local_receiver;

    void start() & noexcept {
        if (condition) {
            sink->do_escape(std::move(value));
            ex::set_stopped(std::move(local_receiver));
        } else {
            ex::set_value(std::move(local_receiver));
        }
    }
};

template <class ValueType>
struct escape_when_sender {
    using sender_concept = ex::sender_tag;

    escape_sink<ValueType> *sink;
    bool condition;
    ValueType value;

    template <typename, typename... Env>
    static consteval auto get_completion_signatures() noexcept {
        return ex::completion_signatures<ex::set_value_t(),
                                         ex::set_stopped_t()>{};
    }

    template <ex::receiver LocalReceiver>
    auto connect(LocalReceiver rcvr)
        && -> escape_when_op_state<ValueType, LocalReceiver> {
        return {sink, condition, std::move(value), std::move(rcvr)};
    }

    auto get_env() const noexcept -> ex::env<> { return {}; }
};

// ---------------------------------------------------------------------------
// Value-escape sender — like escape_sender but advertises
// set_value_t(ValueType) instead of set_stopped_t(). This makes the escape
// composable in positions that require a value completion (e.g. as a when_all
// child).
//
// It has no Haskell counterpart. `k x` never returns to the code that called
// it, where the work after k.value(x) runs on with x until it observes the
// stop request. The value is needed twice, once for the block and once for
// the local receiver, so ValueType has to be copyable.
// ---------------------------------------------------------------------------
template <class ValueType, class LocalReceiver>
struct value_escape_op_state {
    using operation_state_concept = ex::operation_state_tag;

    escape_sink<ValueType> *sink;
    ValueType value;
    LocalReceiver local_receiver;

    void start() & noexcept {
        sink->do_escape(value);
        ex::set_value(std::move(local_receiver), std::move(value));
    }
};

template <class ValueType>
struct value_escape_sender {
    using sender_concept = ex::sender_tag;

    escape_sink<ValueType> *sink;
    ValueType value;

    template <typename, typename... Env>
    static consteval auto get_completion_signatures() noexcept {
        return ex::completion_signatures<ex::set_value_t(ValueType)>{};
    }

    template <ex::receiver LocalReceiver>
    auto connect(LocalReceiver rcvr)
        && -> value_escape_op_state<ValueType, LocalReceiver> {
        return {sink, std::move(value), std::move(rcvr)};
    }

    auto get_env() const noexcept -> ex::env<> { return {}; }
};

template <class ValueType>
struct escape_factory {
    escape_sink<ValueType> *sink;

    // k x
    auto operator()(ValueType val) const -> escape_sender<ValueType> {
        return {sink, std::move(val)};
    }

    // when cond (k x)
    auto when(bool cond, ValueType val) const -> escape_when_sender<ValueType> {
        return {sink, cond, std::move(val)};
    }

    auto value(ValueType val) const -> value_escape_sender<ValueType> {
        return {sink, std::move(val)};
    }
};

// ---------------------------------------------------------------------------
// void_escape_factory — wraps escape_factory<std::monostate> so that
// operator() takes no arguments, for use with call_cc_void.
// ---------------------------------------------------------------------------
struct void_escape_factory {
    escape_factory<std::monostate> inner;

    auto operator()() const -> escape_sender<std::monostate> {
        return inner(std::monostate{});
    }

    auto value() const -> value_escape_sender<std::monostate> {
        return inner.value(std::monostate{});
    }
};

// ---------------------------------------------------------------------------
// inner_env_t — the environment the inner sender sees. Built from beman's own
// env-composition utilities (the same pattern beman's let adaptor uses): a
// prop overriding get_stop_token with the local inplace_stop_token, joined
// over a forwarding view of the outer environment. Used both at runtime and
// for completion-signature derivation, so the two always agree.
// ---------------------------------------------------------------------------
template <class OuterEnv>
using inner_env_t = decltype(ex::detail::join_env(
    ex::prop{ex::get_stop_token, std::declval<ex::inplace_stop_token>()},
    ex::detail::fwd_env(std::declval<OuterEnv>())));

// ---------------------------------------------------------------------------
// Inner receiver — intercepts the user's inner computation. Its environment
// injects the local stop token. Its completion is the SOLE point that
// completes the outer receiver: if an escape was claimed, deliver the stashed
// value via set_value; otherwise forward the inner sender's own completion.
// ---------------------------------------------------------------------------
template <class SharedState>
struct inner_receiver {
    using receiver_concept = ex::receiver_tag;

    SharedState *shared_state;

    template <class Fallback>
    void finish(Fallback &&fallback) noexcept {
        shared_state->completed.store(true, std::memory_order_release);
        if (shared_state->has_escaped()) {
            ex::set_value(std::move(shared_state->outer_receiver),
                          std::move(*shared_state->escape_value));
        } else {
            std::forward<Fallback>(fallback)();
        }
    }

    template <class... Args>
    void set_value(Args &&...args) && noexcept {
        finish([&] {
            ex::set_value(std::move(shared_state->outer_receiver),
                          std::forward<Args>(args)...);
        });
    }

    template <class Error>
    void set_error(Error &&err) && noexcept {
        finish([&] {
            ex::set_error(std::move(shared_state->outer_receiver),
                          std::forward<Error>(err));
        });
    }

    void set_stopped() && noexcept {
        finish(
            [&] { ex::set_stopped(std::move(shared_state->outer_receiver)); });
    }

    auto get_env() const noexcept {
        return ex::detail::join_env(
            ex::prop{ex::get_stop_token, shared_state->stop_source.get_token()},
            ex::detail::fwd_env(ex::get_env(shared_state->outer_receiver)));
    }
};

// ---------------------------------------------------------------------------
// stop_forwarder — a trivial callable that bridges outer cancellation to the
// local inplace_stop_source. Replaces std::function<void()> in the stop
// callback so that zero heap allocation is structurally guaranteed.
// ---------------------------------------------------------------------------
template <class SharedStateType>
struct stop_forwarder {
    SharedStateType *shared_state;
    void operator()() const noexcept {
        shared_state->stop_source.request_stop();
    }
};

// ---------------------------------------------------------------------------
// Scheduler affinity.
//
// A block completes wherever its body finishes draining, and a re-entrant
// block starts each shot wherever the shot before it completed. An escape
// started on another execution agent therefore moves the rest of the
// computation to that agent. `ex::affine` is the model's answer to that: it
// makes a sender complete on the scheduler it was started on, the one the
// receiver's environment reports through get_start_scheduler.
//
// Both blocks customize it. A block completes where its last shot does, so
// `ex::affine(block)` is the same block with every shot affined: the body,
// and for the re-entrant block each rest. Every shot then completes on the
// start scheduler, so the next one starts there and the block completes
// there. A shot known to complete where it started, such as a chain of just
// and then, is not rescheduled. An escape is not marked that way, on purpose:
// under affine every re-entry goes through the scheduler, so a loop of
// escapes runs at one stack depth unless that scheduler is inline.
// ---------------------------------------------------------------------------
// e6a0f3d1-7c48-4b2e-9a15-d83b5c7f2046
template <class F>
struct affined {
    F func;

    template <class... Args>
    auto operator()(Args &&...args)
        -> decltype(ex::affine(func(std::forward<Args>(args)...))) {
        return ex::affine(func(std::forward<Args>(args)...));
    }
};
// e6a0f3d1-7c48-4b2e-9a15-d83b5c7f2046 end

// Affining twice is affining once.
template <class F>
struct affined_of {
    using type = affined<F>;
};

template <class F>
struct affined_of<affined<F>> {
    using type = affined<F>;
};

template <class F>
using affined_t = typename affined_of<F>::type;

// ---------------------------------------------------------------------------
// Outer operation state — weaves the pieces together. Owns the shared state by
// value (no heap allocation), then connects and starts the user's inner sender.
//
// The inner operation state is held in manual union storage rather than a
// std::optional because operation states are immovable; placement-new from the
// connect() prvalue constructs it in place via guaranteed copy elision.
// ---------------------------------------------------------------------------
template <class OuterReceiver, class F, class ValueType>
struct call_cc_op_state {
    using operation_state_concept = ex::operation_state_tag;

    using SharedStateType = call_cc_shared_state<OuterReceiver, ValueType>;
    using InnerSenderType =
        std::invoke_result_t<F &, escape_factory<ValueType>>;
    using InnerReceiverType = inner_receiver<SharedStateType>;
    using InnerOpStateType =
        ex::connect_result_t<InnerSenderType, InnerReceiverType>;

    using OuterStopToken = decltype(ex::get_stop_token(
        ex::get_env(std::declval<const OuterReceiver &>())));
    using StopCallback =
        ex::stop_callback_for_t<OuterStopToken,
                                stop_forwarder<SharedStateType>>;

    SharedStateType shared_state;
    F user_func;
    std::optional<StopCallback> stop_callback;

    union inner_storage_t {
        inner_storage_t() {}
        ~inner_storage_t() {}
        InnerOpStateType op;
    };
    inner_storage_t inner_storage{};
    bool started{false};

    call_cc_op_state(OuterReceiver rcvr, F func)
        : shared_state(std::move(rcvr)), user_func(std::move(func)) {}

    call_cc_op_state(const call_cc_op_state &) = delete;
    call_cc_op_state(call_cc_op_state &&) = delete;
    call_cc_op_state &operator=(const call_cc_op_state &) = delete;
    call_cc_op_state &operator=(call_cc_op_state &&) = delete;

    ~call_cc_op_state() {
        if (started) {
            destroy_exactly(inner_storage.op);
        }
    }

    void start() & noexcept {
        // Upward cancellation: if the outer token is triggered, request stop on
        // our local source so the inner work is cancelled. Registered before
        // the inner op starts; if the outer token is already stopped the
        // callback fires immediately here.
        auto outer_token =
            ex::get_stop_token(ex::get_env(shared_state.outer_receiver));
        stop_callback.emplace(outer_token,
                              stop_forwarder<SharedStateType>{&shared_state});

        escape_factory<ValueType> factory{&shared_state};
        try {
            ::new (&inner_storage.op) InnerOpStateType(ex::connect(
                user_func(factory), InnerReceiverType{&shared_state}));
        } catch (...) {
            // A throwing user factory or connect must be reported through the
            // error channel, not escape this noexcept start() and terminate.
            shared_state.completed.store(true, std::memory_order_release);
            ex::set_error(std::move(shared_state.outer_receiver),
                          std::current_exception());
            return;
        }
        started = true;
        ex::start(inner_storage.op);
    }
};

template <class F, class ValueType>
struct call_cc_sender {
    using sender_concept = ex::sender_tag;

    F user_func;

    // The block's completions are derived from the inner sender (seen through
    // the local stop-token environment), unioned with set_value_t(ValueType)
    // for escape delivery and set_error_t(exception_ptr) for a throwing
    // factory/connect.
    template <typename, typename... Env>
    static consteval auto get_completion_signatures() noexcept {
        using inner_sender =
            std::invoke_result_t<F &, escape_factory<ValueType>>;
        using extra =
            ex::completion_signatures<ex::set_value_t(ValueType),
                                      ex::set_error_t(std::exception_ptr)>;
        if constexpr (sizeof...(Env) == 0) {
            using inner_sigs = ex::completion_signatures_of_t<inner_sender>;
            return ex::detail::meta::unique<
                ex::detail::meta::combine<inner_sigs, extra>>{};
        } else {
            using inner_sigs =
                ex::completion_signatures_of_t<inner_sender,
                                               inner_env_t<Env>...>;
            return ex::detail::meta::unique<
                ex::detail::meta::combine<inner_sigs, extra>>{};
        }
    }

    template <ex::receiver OuterReceiver>
    auto connect(OuterReceiver rcvr)
        && -> call_cc_op_state<OuterReceiver, F, ValueType> {
        return {std::move(rcvr), std::move(user_func)};
    }

    // What ex::affine(block) becomes: the block with its body affined.
    auto affine() && -> call_cc_sender<affined_t<F>, ValueType> {
        return {affined_t<F>{std::move(user_func)}};
    }

    auto affine() const & -> call_cc_sender<affined_t<F>, ValueType> {
        return {affined_t<F>{user_func}};
    }

    auto get_env() const noexcept -> ex::env<> { return {}; }
};

// ---------------------------------------------------------------------------
// The re-entrant block, call_cc<ValueType>(body, rest).
//
// Here the continuation is not the receiver. It is `rest`, a function from a
// value to a sender, and a function can be called again. The block is
//
//     callCC body >>= rest
//
// with k also handed to rest, which is how a Haskell program reaches k after
// the block has returned. `body(k)` runs first. Its value, or the value of an
// escape, goes to `rest(k, x)`, and what that sender completes with is what
// the block completes with.
//
// k is still abortive. An escape abandons whatever is running, the body or
// an earlier rest, by the same stop-and-drain as the one-shot block. Once it
// has drained, its operation state is destroyed and `rest(k, x)` is connected
// into the same storage as a new operation state. Every `rest(k, x)` has the
// same type, so the storage does not grow: a re-entered continuation replaces
// the one before it, where a continuation called from inside itself would
// nest. That is what lets a loop run without allocating.
//
// The next shot is connected and started from inside the completion of the
// shot it replaces, and all of the block's state is in its operation state.
// A shot that completes inside its own start() therefore starts the next
// one further down the same stack. A long loop of such shots needs a
// scheduler, as any synchronous recursion of senders does: ex::affine on
// the block, or a hop written in `rest`.
//
// Each body or rest that runs is a shot. A shot has its own stop source,
// because the escape that ends one shot must not cancel the next.
//
// Two things here have no Haskell counterpart. An error or a stopped
// completion from the body goes to the outer receiver and rest is not run,
// as with let_value. And a stop request from the outer receiver ends the
// block between shots: an escape taken after it completes the block with
// set_stopped and does not start another shot.
// ---------------------------------------------------------------------------

// The receiver of one shot. The body's value is the first argument to rest;
// a rest's value is the block's. `Block` is still incomplete where the
// shot's operation state type is named, so the environment's type is spelled
// from OuterReceiver and not deduced from the block.
template <class Block, class OuterReceiver, bool IsBody>
struct shot_receiver {
    using receiver_concept = ex::receiver_tag;

    Block *block;

    template <class... Args>
    void set_value(Args &&...args) && noexcept {
        block->finish_shot([&] {
            if constexpr (IsBody) {
                block->continue_with(std::forward<Args>(args)...);
            } else {
                block->complete(ex::set_value, std::forward<Args>(args)...);
            }
        });
    }

    template <class Error>
    void set_error(Error &&err) && noexcept {
        block->finish_shot(
            [&] { block->complete(ex::set_error, std::forward<Error>(err)); });
    }

    void set_stopped() && noexcept {
        block->finish_shot([&] { block->complete(ex::set_stopped); });
    }

    auto get_env() const noexcept -> decltype(ex::detail::join_env(
        ex::prop{ex::get_stop_token, std::declval<ex::inplace_stop_token>()},
        ex::detail::fwd_env(
            ex::get_env(std::declval<const OuterReceiver &>())))) {
        return ex::detail::join_env(
            ex::prop{ex::get_stop_token, block->stop_source->get_token()},
            ex::detail::fwd_env(ex::get_env(block->outer_receiver)));
    }
};

template <class OuterReceiver, class F, class G, class ValueType>
struct reentrant_op_state final : escape_sink<ValueType> {
    using operation_state_concept = ex::operation_state_tag;

    using BodySenderType = std::invoke_result_t<F &, escape_factory<ValueType>>;
    using RestSenderType =
        std::invoke_result_t<G &, escape_factory<ValueType>, ValueType>;
    using BodyReceiverType =
        shot_receiver<reentrant_op_state, OuterReceiver, true>;
    using RestReceiverType =
        shot_receiver<reentrant_op_state, OuterReceiver, false>;
    using BodyOpStateType =
        ex::connect_result_t<BodySenderType, BodyReceiverType>;
    using RestOpStateType =
        ex::connect_result_t<RestSenderType, RestReceiverType>;

    struct on_outer_stop {
        reentrant_op_state *block;
        void operator()() const noexcept { block->stop_source->request_stop(); }
    };
    using OuterStopToken = decltype(ex::get_stop_token(
        ex::get_env(std::declval<const OuterReceiver &>())));
    using StopCallback = ex::stop_callback_for_t<OuterStopToken, on_outer_stop>;

    enum class shot_kind { none, body, rest };

    OuterReceiver outer_receiver;
    F body_func;
    G rest_func;

    // Per shot. Declared in this order so that the callback, which reaches
    // the source, goes first.
    std::optional<ex::inplace_stop_source> stop_source;
    std::optional<StopCallback> stop_callback;
    std::atomic<bool> escape_claimed{false};
    std::atomic<bool> escaped{false};
    std::optional<ValueType> escape_value;

    std::atomic<bool> completed{false};  // the block has completed
    std::optional<ValueType> next_value; // the argument of the next rest

    union shot_storage_t {
        shot_storage_t() {}
        ~shot_storage_t() {}
        BodyOpStateType body;
        RestOpStateType rest;
    };
    shot_storage_t shot_storage{};
    shot_kind live{shot_kind::none};
    bool body_started{false};

    reentrant_op_state(OuterReceiver rcvr, F body, G rest)
        : outer_receiver(std::move(rcvr)), body_func(std::move(body)),
          rest_func(std::move(rest)) {}

    reentrant_op_state(const reentrant_op_state &) = delete;
    reentrant_op_state(reentrant_op_state &&) = delete;
    reentrant_op_state &operator=(const reentrant_op_state &) = delete;
    reentrant_op_state &operator=(reentrant_op_state &&) = delete;

    ~reentrant_op_state() { end_shot(); }

    void start() & noexcept { begin_shot(); }

    // Called (possibly from a worker thread) when an escape sender starts.
    void do_escape(ValueType v) noexcept override {
        SMD_CALLCC_HARDENED_PRECONDITION(
            !completed.load(std::memory_order_acquire));
        if (!escape_claimed.exchange(true, std::memory_order_acq_rel)) {
            escape_value.emplace(std::move(v));
            escaped.store(true, std::memory_order_release);
            stop_source->request_stop(); // abandon the rest of this shot
        }
    }

    // The single completion of the live shot. An escape claimed during the
    // shot re-enters; otherwise the shot's own completion is acted on.
    template <class Fallback>
    void finish_shot(Fallback &&fallback) noexcept {
        if (escaped.load(std::memory_order_acquire)) {
            continue_with(std::move(*escape_value));
        } else {
            std::forward<Fallback>(fallback)();
        }
    }

    template <class... Args>
    void continue_with(Args &&...args) noexcept {
        try {
            next_value.emplace(std::forward<Args>(args)...);
        } catch (...) {
            complete(ex::set_error, std::current_exception());
            return;
        }
        begin_shot();
    }

    // Completes the outer receiver. Nothing may touch the block afterwards.
    template <class Tag, class... Args>
    void complete(Tag tag, Args &&...args) noexcept {
        completed.store(true, std::memory_order_release);
        tag(std::move(outer_receiver), std::forward<Args>(args)...);
    }

    // Destroys the previous shot, if any, then connects and starts the next.
    // For a re-entry this runs inside the completion of the shot it destroys.
    void begin_shot() noexcept {
        // Checked before anything is destroyed: a stop request may be what is
        // completing the previous shot, with its stop source still in use.
        if (body_started &&
            ex::get_stop_token(ex::get_env(outer_receiver)).stop_requested()) {
            complete(ex::set_stopped);
            return;
        }
        end_shot();
        escape_value.reset();
        escaped.store(false, std::memory_order_relaxed);
        escape_claimed.store(false, std::memory_order_release);
        stop_source.emplace();
        stop_callback.emplace(ex::get_stop_token(ex::get_env(outer_receiver)),
                              on_outer_stop{this});

        escape_factory<ValueType> factory{this};
        try {
            if (!body_started) {
                body_started = true;
                ::new (&shot_storage.body) BodyOpStateType(
                    ex::connect(body_func(factory), BodyReceiverType{this}));
                live = shot_kind::body;
            } else {
                ::new (&shot_storage.rest) RestOpStateType(
                    ex::connect(rest_func(factory, std::move(*next_value)),
                                RestReceiverType{this}));
                live = shot_kind::rest;
            }
        } catch (...) {
            // A throwing body, rest, or connect is reported on the error
            // channel.
            complete(ex::set_error, std::current_exception());
            return;
        }
        if (live == shot_kind::body) {
            ex::start(shot_storage.body);
        } else {
            ex::start(shot_storage.rest);
        }
    }

    void end_shot() noexcept {
        stop_callback.reset();
        if (live == shot_kind::body) {
            destroy_exactly(shot_storage.body);
        } else if (live == shot_kind::rest) {
            destroy_exactly(shot_storage.rest);
        }
        live = shot_kind::none;
        stop_source.reset();
    }
};

template <class Signature>
struct is_not_value_completion : std::true_type {};

template <class... Args>
struct is_not_value_completion<ex::set_value_t(Args...)> : std::false_type {};

template <class F, class G, class ValueType>
struct reentrant_call_cc_sender {
    using sender_concept = ex::sender_tag;

    F body_func;
    G rest_func;

    // The block completes as rest does. The body contributes its error and
    // stopped completions, which bypass rest. set_error_t(exception_ptr) is
    // for a throwing body, rest, or connect, and set_stopped_t() for an
    // outer stop request between shots.
    template <typename, typename... Env>
    static consteval auto get_completion_signatures() noexcept {
        using body_sender =
            std::invoke_result_t<F &, escape_factory<ValueType>>;
        using rest_sender =
            std::invoke_result_t<G &, escape_factory<ValueType>, ValueType>;
        using extra =
            ex::completion_signatures<ex::set_error_t(std::exception_ptr),
                                      ex::set_stopped_t()>;
        if constexpr (sizeof...(Env) == 0) {
            using body_sigs = ex::completion_signatures_of_t<body_sender>;
            using rest_sigs = ex::completion_signatures_of_t<rest_sender>;
            return ex::detail::meta::unique<ex::detail::meta::combine<
                ex::detail::meta::filter<is_not_value_completion, body_sigs>,
                rest_sigs, extra>>{};
        } else {
            using body_sigs =
                ex::completion_signatures_of_t<body_sender,
                                               inner_env_t<Env>...>;
            using rest_sigs =
                ex::completion_signatures_of_t<rest_sender,
                                               inner_env_t<Env>...>;
            return ex::detail::meta::unique<ex::detail::meta::combine<
                ex::detail::meta::filter<is_not_value_completion, body_sigs>,
                rest_sigs, extra>>{};
        }
    }

    template <ex::receiver OuterReceiver>
    auto connect(OuterReceiver rcvr)
        && -> reentrant_op_state<OuterReceiver, F, G, ValueType> {
        return {std::move(rcvr), std::move(body_func), std::move(rest_func)};
    }

    // What ex::affine(block) becomes: the block with every shot affined.
    auto affine()
        && -> reentrant_call_cc_sender<affined_t<F>, affined_t<G>, ValueType> {
        return {affined_t<F>{std::move(body_func)},
                affined_t<G>{std::move(rest_func)}};
    }

    auto affine() const
        & -> reentrant_call_cc_sender<affined_t<F>, affined_t<G>, ValueType> {
        return {affined_t<F>{body_func}, affined_t<G>{rest_func}};
    }

    auto get_env() const noexcept -> ex::env<> { return {}; }
};

// ---------------------------------------------------------------------------
// Deduction traits — extract ValueType from a typed escape_factory parameter.
// Only works for non-generic lambdas (operator() is not a template).
// ---------------------------------------------------------------------------
template <class>
struct extract_escape_value;

template <class V>
struct extract_escape_value<escape_factory<V>> {
    using type = V;
};

template <class V>
struct extract_escape_value<const escape_factory<V>> {
    using type = V;
};

template <class F>
struct deduce_value_type;

template <class C, class R, class Param>
struct deduce_value_type<R (C::*)(Param) const> {
    using type =
        typename extract_escape_value<std::remove_cvref_t<Param>>::type;
};

template <class C, class R, class Param>
struct deduce_value_type<R (C::*)(Param)> {
    using type =
        typename extract_escape_value<std::remove_cvref_t<Param>>::type;
};

template <class F>
using deduce_value_type_t = typename deduce_value_type<
    decltype(&std::remove_cvref_t<F>::operator())>::type;

} // namespace callcc_detail

// escape_fn<V> — a public alias for the escape factory, so users can annotate
// lambda parameters for call_cc_from deduction.
template <class ValueType>
using escape_fn = callcc_detail::escape_factory<ValueType>;

// ---------------------------------------------------------------------------
// call_cc<ValueType>(f) — the sender factory. `f` is invoked with an escape
// factory `k`; `k(x)` produces an escape sender which, when started, performs
// the early exit, and `k.when(cond, x)` one that does so only if `cond`.
// ValueType is explicit because the escape factory's signature must be known
// before `f` is invoked. Each connect of the returned sender is an independent
// block with its own continuation.
// ---------------------------------------------------------------------------
// 7bf0bd50-45fa-4b39-9724-a2f594bf5442
template <class ValueType, class F>
auto call_cc(F func) -> callcc_detail::call_cc_sender<F, ValueType> {
    return {std::move(func)};
}
// 7bf0bd50-45fa-4b39-9724-a2f594bf5442 end

// ---------------------------------------------------------------------------
// call_cc<ValueType>(body, rest) — the re-entrant block: callCC body >>= rest,
// with the continuation given as a function so that it can be run again.
// `body(k)` returns a sender whose value is a ValueType. `rest(k, x)` takes
// the escape factory and that value, and returns the sender whose completion
// is the block's. Starting `k(y)` from the body or from a rest abandons what
// is running and runs `rest(k, y)` as a new operation state.
// ---------------------------------------------------------------------------
// 3411de17-a47e-4626-81d8-9079ed469801
template <class ValueType, class F, class G>
auto call_cc(F body, G rest)
    -> callcc_detail::reentrant_call_cc_sender<F, G, ValueType> {
    return {std::move(body), std::move(rest)};
}
// 3411de17-a47e-4626-81d8-9079ed469801 end

// ---------------------------------------------------------------------------
// call_cc_void(f) — convenience for early-exit with no meaningful value.
// The escape factory's operator() takes no arguments; the underlying value
// type is std::monostate.
// ---------------------------------------------------------------------------
template <class F>
auto call_cc_void(F func) {
    return call_cc<std::monostate>(
        [f = std::move(func)](
            callcc_detail::escape_factory<std::monostate> esc) {
            return f(callcc_detail::void_escape_factory{esc});
        });
}

// ---------------------------------------------------------------------------
// call_cc_from(f) — deduces ValueType from the callable's parameter type.
// Requires a non-generic lambda with a single escape_fn<V> parameter.
// ---------------------------------------------------------------------------
template <class F>
auto call_cc_from(F func) {
    using ValueType = callcc_detail::deduce_value_type_t<F>;
    return call_cc<ValueType>(std::move(func));
}

} // namespace smd

#endif // INCLUDED_SMD_CALLCC_CALL_CC
