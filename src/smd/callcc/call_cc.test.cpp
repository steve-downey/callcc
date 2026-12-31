// call_cc.test.cpp                                                   -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <smd/callcc/call_cc.hpp>

#include <catch2/catch_test_macros.hpp>

#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

namespace ex = ::beman::execution;

TEST_CASE("call_cc header includes cleanly", "[callcc][scaffold]") {
    STATIC_REQUIRE(ex::sender<decltype(ex::just(1))>);
}

namespace {
// A minimal receiver that records which completion channel fired.
struct probe_receiver {
    using receiver_concept = ex::receiver_tag;
    int* value;
    bool* errored;
    bool* stopped;
    void set_value(int v) && noexcept { *value = v; }
    void set_error(std::exception_ptr) && noexcept { *errored = true; }
    void set_stopped() && noexcept { *stopped = true; }
};
}  // namespace

TEST_CASE("shared_state stashes the escaped value without completing outer", "[callcc][shared_state]") {
    int  value   = 0;
    bool errored = false;
    bool stopped = false;

    smd::callcc_detail::call_cc_shared_state<probe_receiver, int> ss{
        probe_receiver{&value, &errored, &stopped}};

    REQUIRE_FALSE(ss.has_escaped());
    REQUIRE_FALSE(ss.stop_source.stop_requested());

    ss.do_escape(7);
    REQUIRE(ss.has_escaped());
    REQUIRE(*ss.escape_value == 7);
    REQUIRE(ss.stop_source.stop_requested());  // escape requests downward stop
    // do_escape does NOT complete the outer receiver (drain-then-complete).
    REQUIRE(value == 0);
    REQUIRE_FALSE(errored);
    REQUIRE_FALSE(stopped);

    // A second escape is dropped (one-shot winner latch).
    ss.do_escape(99);
    REQUIRE(*ss.escape_value == 7);
}

namespace {
// A local receiver recording the channel the escape sender completes it with.
struct local_probe {
    using receiver_concept = ex::receiver_tag;
    bool* got_value;
    bool* got_stopped;
    void set_value(int) && noexcept { *got_value = true; }
    void set_error(std::exception_ptr) && noexcept {}
    void set_stopped() && noexcept { *got_stopped = true; }
};
}  // namespace

TEST_CASE("escape sender stops its local receiver and stashes the value", "[callcc][escape]") {
    int  value   = 0;
    bool errored = false;
    bool stopped = false;

    using shared_t = smd::callcc_detail::call_cc_shared_state<probe_receiver, int>;
    shared_t ss{probe_receiver{&value, &errored, &stopped}};

    smd::callcc_detail::escape_factory<int> factory{&ss};
    auto sndr = factory(55);
    STATIC_REQUIRE(ex::sender<decltype(sndr)>);

    bool got_value = false, got_stopped = false;
    auto op = ex::connect(std::move(sndr), local_probe{&got_value, &got_stopped});
    ex::start(op);

    REQUIRE(got_stopped);          // local receiver is stopped, not valued
    REQUIRE_FALSE(got_value);
    REQUIRE(ss.has_escaped());     // value delivered out-of-band to the sink
    REQUIRE(*ss.escape_value == 55);
    REQUIRE(ss.stop_source.stop_requested());
}

TEST_CASE("inner receiver injects the local stop token; forwards or substitutes", "[callcc][inner]") {
    int  value   = 0;
    bool errored = false;
    bool stopped = false;

    using shared_t = smd::callcc_detail::call_cc_shared_state<probe_receiver, int>;

    SECTION("no escape: forwards the inner value") {
        shared_t ss{probe_receiver{&value, &errored, &stopped}};
        smd::callcc_detail::inner_receiver<shared_t> rcvr{&ss};
        STATIC_REQUIRE(ex::receiver<decltype(rcvr)>);

        auto token = ex::get_stop_token(ex::get_env(rcvr));
        REQUIRE_FALSE(token.stop_requested());
        ss.stop_source.request_stop();
        REQUIRE(token.stop_requested());  // env hands out the local token

        std::move(rcvr).set_value(33);
        REQUIRE(value == 33);
    }

    SECTION("escaped: substitutes the stashed value") {
        shared_t ss{probe_receiver{&value, &errored, &stopped}};
        ss.do_escape(88);
        smd::callcc_detail::inner_receiver<shared_t> rcvr{&ss};
        std::move(rcvr).set_stopped();   // inner drained as stopped
        REQUIRE(value == 88);            // escaped value delivered instead
    }
}

#include <stdexcept>

TEST_CASE("call_cc normal completion forwards inner value", "[callcc]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) { return ex::just(42); });
    auto [v]  = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 42);
}

TEST_CASE("call_cc escape completes outer with escaped value", "[callcc][escape]") {
    auto work = smd::call_cc<int>([](auto escape) { return escape(99); });
    auto [v]  = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 99);
}

TEST_CASE("call_cc forwards inner errors with identity", "[callcc][error]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) {
        return ex::just(0) | ex::then([](int) -> int {
                   throw std::runtime_error{"boom"};
               });
    });
    bool errored = false;
    try {
        ex::sync_wait(std::move(work));
        FAIL("expected sync_wait to throw");
    } catch (const std::runtime_error& e) {
        errored = true;
        REQUIRE(std::string{e.what()} == "boom");  // the inner error, not a stray one
    }
    REQUIRE(errored);
}

TEST_CASE("call_cc reports a throwing factory via set_error (no terminate)", "[callcc][error]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) -> decltype(ex::just(0)) {
        throw std::runtime_error{"factory boom"};
    });
    try {
        ex::sync_wait(std::move(work));
        FAIL("expected sync_wait to throw");
    } catch (const std::runtime_error& e) {
        REQUIRE(std::string{e.what()} == "factory boom");
    }
}

TEST_CASE("call_cc carries a non-exception_ptr inner error", "[callcc][error][sigs]") {
    auto work =
        smd::call_cc<int>([](auto /*escape*/) {
            return ex::just_error(std::make_error_code(std::errc::invalid_argument));
        })
        | ex::upon_error([](auto /*err*/) { return -1; });

    STATIC_REQUIRE(ex::sender_in<decltype(work), ex::env<>>);

    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == -1);  // the error_code channel was actually carried + recovered
}

TEST_CASE("call_cc propagates upward cancellation to inner work", "[callcc][cancel]") {
    ex::inplace_stop_source outer_src;
    bool inner_saw_stop = false;

    auto work = smd::call_cc<int>([&](auto /*escape*/) {
        return ex::read_env(ex::get_stop_token) | ex::then([&](auto tok) {
                   inner_saw_stop = tok.stop_requested();
                   return 0;
               });
    });

    auto stoppable = ex::write_env(
        std::move(work),
        ex::prop{ex::get_stop_token, outer_src.get_token()});

    outer_src.request_stop();  // before start: callback fires during start()
    ex::sync_wait(std::move(stoppable));
    REQUIRE(inner_saw_stop == true);
}

// --- Drain-then-complete: an escape must not complete the outer receiver until
// the inner operation itself completes. We use a custom inner sender that fires
// an escape on start (stashing the value + requesting stop) and then stays
// pending until the test releases it — proving, deterministically, that the
// outer stays pending after the escape and only completes when the inner op
// drains. (A bare escape cannot be a when_all child: it completes set_stopped
// only, and beman's when_all requires each child to have one value completion.)
namespace {
struct manual_controller {
    std::function<void()> release;
    bool                  started{false};
};

template <class R>
struct escape_then_wait_op {
    using operation_state_concept = ex::operation_state_tag;
    smd::callcc_detail::escape_factory<int> esc;
    manual_controller*                      ctrl;
    R                                       receiver;

    void start() & noexcept {
        // Fire the escape synchronously: stashes the value + requests stop, and
        // completes the throwaway receiver with set_stopped.
        struct sink_rcvr {
            using receiver_concept = ex::receiver_tag;
            void set_value(int) && noexcept {}
            void set_error(std::exception_ptr) && noexcept {}
            void set_stopped() && noexcept {}
        };
        auto esc_op = ex::connect(esc(123), sink_rcvr{});
        ex::start(esc_op);

        // Now remain pending; the test completes us later.
        ctrl->started = true;
        ctrl->release = [this] { ex::set_value(std::move(receiver), 7); };
    }
};

struct escape_then_wait_sender {
    using sender_concept = ex::sender_tag;
    smd::callcc_detail::escape_factory<int> esc;
    manual_controller*                      ctrl;

    template <typename, typename...>
    static consteval auto get_completion_signatures() noexcept {
        return ex::completion_signatures<ex::set_value_t(int)>{};
    }
    template <ex::receiver R>
    auto connect(R r) && -> escape_then_wait_op<R> {
        return {esc, ctrl, std::move(r)};
    }
    auto get_env() const noexcept -> ex::env<> { return {}; }
};

struct drain_receiver {
    using receiver_concept = ex::receiver_tag;
    std::optional<int>* out;
    bool*               errored;
    bool*               stopped;
    void set_value(int v) && noexcept { *out = v; }
    void set_error(std::exception_ptr) && noexcept { *errored = true; }
    void set_stopped() && noexcept { *stopped = true; }
};
}  // namespace

TEST_CASE("call_cc escape waits for the inner op to drain before completing outer", "[callcc][cancel][drain]") {
    manual_controller ctrl;

    auto work = smd::call_cc<int>([&](auto escape) {
        return escape_then_wait_sender{escape, &ctrl};
    });

    std::optional<int> out;
    bool               errored = false;
    bool               stopped = false;
    auto op = ex::connect(std::move(work), drain_receiver{&out, &errored, &stopped});
    ex::start(op);

    // Escape fired (value stashed, stop requested), but the inner op has not
    // completed, so the outer must still be pending. Under the original bug the
    // escape would have completed the outer here.
    REQUIRE(ctrl.started);
    REQUIRE_FALSE(out.has_value());
    REQUIRE_FALSE(errored);
    REQUIRE_FALSE(stopped);

    // Drain the inner op; only now does the outer complete, with the escaped value.
    ctrl.release();
    REQUIRE(out.has_value());
    REQUIRE(*out == 123);
}

// --- The callCC equations, for the one-shot fragment. Each test names the
// Haskell equation it checks, with `just` for return, `let_value` for >>=,
// and `sync_wait` for runContT at the outermost continuation.

TEST_CASE("law: callCC (\\_ -> m) = m, on every channel", "[callcc][law]") {
    SECTION("value") {
        auto work = smd::call_cc<int>([](auto /*k*/) { return ex::just(42); });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == 42);
    }
    SECTION("stopped") {
        auto work =
            smd::call_cc<int>([](auto /*k*/) { return ex::just_stopped(); });
        REQUIRE_FALSE(ex::sync_wait(std::move(work)).has_value());
    }
}

TEST_CASE("law: callCC (\\k -> k x >>= g) = return x", "[callcc][law]") {
    bool g_ran = false;
    auto work = smd::call_cc<int>([&](auto k) {
        return k(7) | ex::let_value([&] {
                   g_ran = true;
                   return ex::just(0);
               });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 7);
    REQUIRE_FALSE(g_ran); // the local continuation was abandoned
}

TEST_CASE("law: callCC (\\k -> m >>= k) = m", "[callcc][law]") {
    auto work = smd::call_cc<int>([](auto k) {
        return ex::just(20) | ex::then([](int x) { return x + 1; }) |
               ex::let_value([k](int x) { return k(x); });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 21);
}

TEST_CASE("law: an outer k abandons every block inside it", "[callcc][law]") {
    // callCC (\k1 -> callCC (\_ -> k1 5) >>= g) = return 5
    bool g_ran = false;
    auto work = smd::call_cc<int>([&](auto k1) {
        return smd::call_cc<int>([k1](auto /*k2*/) { return k1(5); }) |
               ex::then([&](int x) {
                   g_ran = true;
                   return x + 1;
               });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 5);
    REQUIRE_FALSE(g_ran);
}

TEST_CASE("law: an inner k returns only from its own block", "[callcc][law]") {
    // callCC (\_ -> callCC (\k2 -> k2 5) >>= g) = g 5
    auto work = smd::call_cc<int>([](auto /*k1*/) {
        return smd::call_cc<int>([](auto k2) { return k2(5); }) |
               ex::then([](int x) { return x + 1; });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 6);
}

TEST_CASE("the continuation is used once: the first escape wins",
          "[callcc][law]") {
    // A stopped handler runs while the body unwinds. It can neither replace
    // the escaped value nor escape a second time.
    SECTION("a stopped handler cannot replace the escaped value") {
        auto work = smd::call_cc<int>(
            [](auto k) { return k(1) | ex::upon_stopped([] { return 2; }); });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == 1);
    }
    SECTION("a second escape is ignored") {
        auto work = smd::call_cc<int>([](auto k) {
            return k(1) | ex::let_stopped([k] { return k(2); });
        });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == 1);
    }
}

TEST_CASE("when cond (k x): the conditional escape", "[callcc][when]") {
    // safeDouble n = callCC $ \k -> do { when (n < 0) (k (-1)); return (n * 2)
    // }
    auto safe_double = [](int n) {
        return smd::call_cc<int>([n](auto k) {
            return k.when(n < 0, -1) | ex::then([n] { return n * 2; });
        });
    };
    SECTION("condition false: the body runs on") {
        auto [v] = ex::sync_wait(safe_double(21)).value();
        REQUIRE(v == 42);
    }
    SECTION("condition true: escapes") {
        auto [v] = ex::sync_wait(safe_double(-5)).value();
        REQUIRE(v == -1);
    }
    SECTION("it has a value completion, so it can be a when_all child") {
        bool sibling_tail_ran = false;
        auto work = smd::call_cc<int>([&](auto k) {
            return ex::when_all(k.when(true, 7), ex::just(1)) |
                   ex::then([&](int x) {
                       sibling_tail_ran = true;
                       return x;
                   });
        });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == 7);
        REQUIRE_FALSE(sibling_tail_ran);
    }
}

TEST_CASE("each connect of a call_cc sender is an independent block",
          "[callcc][multishot]") {
    // A ContT value can be run more than once. So can the sender: every
    // connect makes a new operation state with its own continuation.
    int bodies = 0;
    auto work = smd::call_cc<int>([&](auto k) {
        ++bodies;
        return k(bodies);
    });
    auto again = work;
    auto [a] = ex::sync_wait(work).value();
    auto [b] = ex::sync_wait(std::move(again)).value();
    REQUIRE(a == 1);
    REQUIRE(b == 2);
    REQUIRE(bodies == 2);
}

// --- A late escape. The escape factory is carried out of the block and
// started after the body has completed. In Haskell this re-enters the
// continuation. Here the continuation is a receiver that has already been
// completed, so it is a hardened precondition violation, and the program is
// ended. The violating program runs in a child process.
#if __has_include(<sys/wait.h>) && __has_include(<unistd.h>)
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>

namespace {
// Runs `f` in a child process. True if the child did not exit normally.
template <class F>
bool ends_the_program(F f) {
    const pid_t child = ::fork();
    if (child == 0) {
        // Keep the violation report out of the test log.
        if (std::freopen("/dev/null", "w", stderr) == nullptr) {
            ::_exit(2);
        }
        f();
        ::_exit(0);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    return !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
} // namespace

TEST_CASE("an escape started after the body has completed violates a hardened "
          "precondition",
          "[callcc][precondition]") {
    SECTION("an escape while the body runs is within the contract") {
        REQUIRE_FALSE(ends_the_program([] {
            ex::sync_wait(smd::call_cc<int>([](auto k) { return k(1); }));
        }));
    }
    SECTION("an escape after the body has completed is not") {
        REQUIRE(ends_the_program([] {
            std::optional<smd::callcc_detail::escape_factory<int>> leaked;
            auto work = smd::call_cc<int>([&](auto k) {
                            leaked = k;
                            return ex::just(1);
                        }) |
                        ex::let_value([&](int x) { return (*leaked)(x + 1); }) |
                        ex::upon_stopped([] { return -1; });
            ex::sync_wait(std::move(work));
        }));
    }
}
#endif
