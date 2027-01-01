// call_cc.test.cpp                                                   -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <smd/callcc/call_cc.hpp>

#include <smd/callcc/cont.test.hpp>

#include <catch2/catch_test_macros.hpp>

#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace ex = ::beman::execution;

TEST_CASE("call_cc header includes cleanly", "[callcc][scaffold]") {
    STATIC_REQUIRE(ex::sender<decltype(ex::just(1))>);
}

namespace {
// A minimal receiver that records which completion channel fired.
struct probe_receiver {
    using receiver_concept = ex::receiver_tag;
    int *value;
    bool *errored;
    bool *stopped;
    void set_value(int v) && noexcept { *value = v; }
    void set_error(std::exception_ptr) && noexcept { *errored = true; }
    void set_stopped() && noexcept { *stopped = true; }
};
} // namespace

TEST_CASE("shared_state stashes the escaped value without completing outer",
          "[callcc][shared_state]") {
    int value = 0;
    bool errored = false;
    bool stopped = false;

    smd::callcc_detail::call_cc_shared_state<probe_receiver, int> ss{
        probe_receiver{&value, &errored, &stopped}};

    REQUIRE_FALSE(ss.has_escaped());
    REQUIRE_FALSE(ss.stop_source.stop_requested());

    ss.do_escape(7);
    REQUIRE(ss.has_escaped());
    REQUIRE(*ss.escape_value == 7);
    REQUIRE(ss.stop_source.stop_requested()); // escape requests downward stop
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
    bool *got_value;
    bool *got_stopped;
    void set_value(int) && noexcept { *got_value = true; }
    void set_error(std::exception_ptr) && noexcept {}
    void set_stopped() && noexcept { *got_stopped = true; }
};
} // namespace

TEST_CASE("escape sender stops its local receiver and stashes the value",
          "[callcc][escape]") {
    int value = 0;
    bool errored = false;
    bool stopped = false;

    using shared_t =
        smd::callcc_detail::call_cc_shared_state<probe_receiver, int>;
    shared_t ss{probe_receiver{&value, &errored, &stopped}};

    smd::callcc_detail::escape_factory<int> factory{&ss};
    auto sndr = factory(55);
    STATIC_REQUIRE(ex::sender<decltype(sndr)>);

    bool got_value = false, got_stopped = false;
    auto op =
        ex::connect(std::move(sndr), local_probe{&got_value, &got_stopped});
    ex::start(op);

    REQUIRE(got_stopped); // local receiver is stopped, not valued
    REQUIRE_FALSE(got_value);
    REQUIRE(ss.has_escaped()); // value delivered out-of-band to the sink
    REQUIRE(*ss.escape_value == 55);
    REQUIRE(ss.stop_source.stop_requested());
}

TEST_CASE(
    "inner receiver injects the local stop token; forwards or substitutes",
    "[callcc][inner]") {
    int value = 0;
    bool errored = false;
    bool stopped = false;

    using shared_t =
        smd::callcc_detail::call_cc_shared_state<probe_receiver, int>;

    SECTION("no escape: forwards the inner value") {
        shared_t ss{probe_receiver{&value, &errored, &stopped}};
        smd::callcc_detail::inner_receiver<shared_t> rcvr{&ss};
        STATIC_REQUIRE(ex::receiver<decltype(rcvr)>);

        auto token = ex::get_stop_token(ex::get_env(rcvr));
        REQUIRE_FALSE(token.stop_requested());
        ss.stop_source.request_stop();
        REQUIRE(token.stop_requested()); // env hands out the local token

        std::move(rcvr).set_value(33);
        REQUIRE(value == 33);
    }

    SECTION("escaped: substitutes the stashed value") {
        shared_t ss{probe_receiver{&value, &errored, &stopped}};
        ss.do_escape(88);
        smd::callcc_detail::inner_receiver<shared_t> rcvr{&ss};
        std::move(rcvr).set_stopped(); // inner drained as stopped
        REQUIRE(value == 88);          // escaped value delivered instead
    }
}

#include <stdexcept>

TEST_CASE("call_cc normal completion forwards inner value", "[callcc]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) { return ex::just(42); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 42);
}

TEST_CASE("call_cc escape completes outer with escaped value",
          "[callcc][escape]") {
    auto work = smd::call_cc<int>([](auto escape) { return escape(99); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 99);
}

TEST_CASE("call_cc forwards inner errors with identity", "[callcc][error]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) {
        return ex::just(0) |
               ex::then([](int) -> int { throw std::runtime_error{"boom"}; });
    });
    bool errored = false;
    try {
        ex::sync_wait(std::move(work));
        FAIL("expected sync_wait to throw");
    } catch (const std::runtime_error &e) {
        errored = true;
        REQUIRE(std::string{e.what()} ==
                "boom"); // the inner error, not a stray one
    }
    REQUIRE(errored);
}

TEST_CASE("call_cc reports a throwing factory via set_error (no terminate)",
          "[callcc][error]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) -> decltype(ex::just(0)) {
        throw std::runtime_error{"factory boom"};
    });
    try {
        ex::sync_wait(std::move(work));
        FAIL("expected sync_wait to throw");
    } catch (const std::runtime_error &e) {
        REQUIRE(std::string{e.what()} == "factory boom");
    }
}

TEST_CASE("call_cc carries a non-exception_ptr inner error",
          "[callcc][error][sigs]") {
    auto work = smd::call_cc<int>([](auto /*escape*/) {
                    return ex::just_error(
                        std::make_error_code(std::errc::invalid_argument));
                }) |
                ex::upon_error([](auto /*err*/) { return -1; });

    STATIC_REQUIRE(ex::sender_in<decltype(work), ex::env<>>);

    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == -1); // the error_code channel was actually carried + recovered
}

TEST_CASE("call_cc propagates upward cancellation to inner work",
          "[callcc][cancel]") {
    ex::inplace_stop_source outer_src;
    bool inner_saw_stop = false;

    auto work = smd::call_cc<int>([&](auto /*escape*/) {
        return ex::read_env(ex::get_stop_token) | ex::then([&](auto tok) {
                   inner_saw_stop = tok.stop_requested();
                   return 0;
               });
    });

    auto stoppable = ex::write_env(
        std::move(work), ex::prop{ex::get_stop_token, outer_src.get_token()});

    outer_src.request_stop(); // before start: callback fires during start()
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
    bool started{false};
};

struct sink_rcvr {
    using receiver_concept = ex::receiver_tag;
    void set_value(int) && noexcept {}
    void set_error(std::exception_ptr) && noexcept {}
    void set_stopped() && noexcept {}
};

template <class R>
struct escape_then_wait_op {
    using operation_state_concept = ex::operation_state_tag;
    smd::callcc_detail::escape_factory<int> esc;
    manual_controller *ctrl;
    R receiver;

    void start() & noexcept {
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
    manual_controller *ctrl;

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
    std::optional<int> *out;
    bool *errored;
    bool *stopped;
    void set_value(int v) && noexcept { *out = v; }
    void set_error(std::exception_ptr) && noexcept { *errored = true; }
    void set_stopped() && noexcept { *stopped = true; }
};
} // namespace

TEST_CASE(
    "call_cc escape waits for the inner op to drain before completing outer",
    "[callcc][cancel][drain]") {
    manual_controller ctrl;

    auto work = smd::call_cc<int>(
        [&](auto escape) { return escape_then_wait_sender{escape, &ctrl}; });

    std::optional<int> out;
    bool errored = false;
    bool stopped = false;
    auto op =
        ex::connect(std::move(work), drain_receiver{&out, &errored, &stopped});
    ex::start(op);

    // Escape fired (value stashed, stop requested), but the inner op has not
    // completed, so the outer must still be pending. Under the original bug the
    // escape would have completed the outer here.
    REQUIRE(ctrl.started);
    REQUIRE_FALSE(out.has_value());
    REQUIRE_FALSE(errored);
    REQUIRE_FALSE(stopped);

    // Drain the inner op; only now does the outer complete, with the escaped
    // value.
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

// 12490cba-57bc-4c64-b1a7-edfa096ec4c7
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
// 12490cba-57bc-4c64-b1a7-edfa096ec4c7 end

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

// --- call_cc<V>(body, rest): the re-entrant block. It is
//
//     callCC body >>= rest
//
// with k also passed to rest. Where the Haskell program can be written with
// the ContT oracle, the test runs both and compares.
namespace ct = ::smd::cont;

namespace {
// A sender that counts the operation states made from it and how many of
// those are started. It completes with no values.
struct counters {
    int connects{0};
    int starts{0};
};

template <class R>
struct counting_op {
    using operation_state_concept = ex::operation_state_tag;
    counters *n;
    R receiver;

    void start() & noexcept {
        ++n->starts;
        ex::set_value(std::move(receiver));
    }
};

struct counting_sender {
    using sender_concept = ex::sender_tag;
    counters *n;

    template <typename, typename...>
    static consteval auto get_completion_signatures() noexcept {
        return ex::completion_signatures<ex::set_value_t()>{};
    }
    template <ex::receiver R>
    auto connect(R r) const -> counting_op<R> {
        ++n->connects;
        return {n, std::move(r)};
    }
    auto get_env() const noexcept -> ex::env<> { return {}; }
};

// runContT m return, at the outermost continuation.
template <class M>
auto oracle(const ct::cont_t<M> &m) {
    auto [v] = ex::sync_wait(ct::eval(m)).value();
    return v;
}
} // namespace

TEST_CASE("law: callCC (\\_ -> m) >>= rest = m >>= rest",
          "[callcc][reentrant][law]") {
    auto work =
        smd::call_cc<int>([](auto /*k*/) { return ex::just(4); },
                          [](auto /*k*/, int x) { return ex::just(x * 10); });
    auto [v] = ex::sync_wait(std::move(work)).value();

    auto m = ct::bind(ct::call_cc([](auto /*k*/) { return ct::pure(4); }),
                      [](int x) { return ct::pure(x * 10); });
    REQUIRE(v == 40);
    REQUIRE(v == oracle(m));
}

// fbefc060-0c90-471e-a52f-c8e0a61ee9b7
TEST_CASE("law: callCC (\\k -> k x >>= g) >>= rest = rest x",
          "[callcc][reentrant][law]") {
    bool g_ran = false;
    auto work = smd::call_cc<int>(
        [&](auto k) {
            return k(7) | ex::let_value([&] {
                       g_ran = true;
                       return ex::just(0);
                   });
        },
        [](auto /*k*/, int x) { return ex::just(x * 10); });
    auto [v] = ex::sync_wait(std::move(work)).value();

    auto m =
        ct::bind(ct::call_cc([](auto k) {
                     return ct::bind(k(7), [](int) { return ct::pure(0); });
                 }),
                 [](int x) { return ct::pure(x * 10); });
    REQUIRE(v == 70);
    REQUIRE(v == oracle(m));
    REQUIRE_FALSE(g_ran);
}
// fbefc060-0c90-471e-a52f-c8e0a61ee9b7 end

TEST_CASE("the block completes as rest does, whatever V is",
          "[callcc][reentrant]") {
    SECTION("a value of another type") {
        auto work = smd::call_cc<int>(
            [](auto /*k*/) { return ex::just(4); },
            [](auto /*k*/, int x) { return ex::just(std::to_string(x)); });
        auto [s] = ex::sync_wait(std::move(work)).value();
        REQUIRE(s == "4");
    }
    SECTION("an error") {
        auto work = smd::call_cc<int>(
            [](auto /*k*/) { return ex::just(4); },
            [](auto /*k*/, int) {
                return ex::just(0) | ex::then([](int) -> int {
                           throw std::runtime_error{"rest boom"};
                       });
            });
        REQUIRE_THROWS_AS(ex::sync_wait(std::move(work)), std::runtime_error);
    }
    SECTION("a rest that throws before it returns a sender") {
        auto work =
            smd::call_cc<int>([](auto /*k*/) { return ex::just(4); },
                              [](auto /*k*/, int) -> decltype(ex::just(0)) {
                                  throw std::runtime_error{"rest factory boom"};
                              });
        REQUIRE_THROWS_AS(ex::sync_wait(std::move(work)), std::runtime_error);
    }
}

TEST_CASE("a body that does not produce a value bypasses rest",
          "[callcc][reentrant]") {
    bool rest_ran = false;
    auto rest = [&](auto /*k*/, int x) {
        rest_ran = true;
        return ex::just(x);
    };
    SECTION("error") {
        auto work = smd::call_cc<int>(
            [](auto /*k*/) {
                return ex::just(0) | ex::then([](int) -> int {
                           throw std::runtime_error{"body boom"};
                       });
            },
            rest);
        REQUIRE_THROWS_AS(ex::sync_wait(std::move(work)), std::runtime_error);
        REQUIRE_FALSE(rest_ran);
    }
    SECTION("stopped") {
        auto work = smd::call_cc<int>(
            [](auto /*k*/) {
                return ex::just_stopped() | ex::then([] { return 0; });
            },
            rest);
        REQUIRE_FALSE(ex::sync_wait(std::move(work)).has_value());
        REQUIRE_FALSE(rest_ran);
    }
}

TEST_CASE("re-entry: k called from rest runs rest again",
          "[callcc][reentrant][multishot]") {
    SECTION("once, as the oracle does") {
        // (let ((v (call/cc (lambda (k) 1)))) (if (= v 1) (k 5) v))
        int entries = 0;
        auto work = smd::call_cc<int>([](auto /*k*/) { return ex::just(1); },
                                      [&](auto k, int v) {
                                          ++entries;
                                          return k.when(v == 1, 5) |
                                                 ex::then([v] { return v; });
                                      });
        auto [r] = ex::sync_wait(std::move(work)).value();

        // The oracle has no conditional, so its continuation tells the two
        // entries apart by the type of the value: first k itself, then 5.
        int oracle_entries = 0;
        auto m = ct::bind(ct::call_cc([](auto k) { return ct::pure(k); }),
                          [&](auto v) {
                              ++oracle_entries;
                              if constexpr (std::integral<decltype(v)>) {
                                  return ct::pure(v);
                              } else {
                                  return v(5);
                              }
                          });
        REQUIRE(r == 5);
        REQUIRE(r == oracle(m));
        REQUIRE(entries == 2);
        REQUIRE(entries == oracle_entries);
    }
    SECTION("in a loop, each time as a new operation state") {
        // do (n, k) <- label 0
        //    when (n < 3) (k (n + 1))
        //    return n
        counters rest_ops;
        std::vector<int> seen;
        auto work = smd::call_cc<int>(
            [](auto /*k*/) { return ex::just(0); },
            [&](auto k, int n) {
                seen.push_back(n);
                return counting_sender{&rest_ops} | ex::let_value([k, n] {
                           return k.when(n < 3, n + 1) |
                                  ex::then([n] { return n; });
                       });
            });
        auto [r] = ex::sync_wait(std::move(work)).value();
        REQUIRE(r == 3);
        REQUIRE(seen == std::vector<int>{0, 1, 2, 3});
        REQUIRE(rest_ops.connects == 4);
        REQUIRE(rest_ops.starts == 4);
    }
}

TEST_CASE("an escape from a nested re-entrant block re-enters the outer one",
          "[callcc][reentrant][multishot]") {
    auto work = smd::call_cc<int>(
        [](auto /*k*/) { return ex::just(0); },
        [](auto k, int n) {
            return smd::call_cc<int>([](auto /*inner*/) { return ex::just(0); },
                                     [k, n](auto /*inner*/, int) {
                                         return k.when(n < 50, n + 1) |
                                                ex::then([n] { return n; });
                                     });
        });
    auto [r] = ex::sync_wait(std::move(work)).value();
    REQUIRE(r == 50);
}

TEST_CASE("a long loop takes a scheduler hop in rest",
          "[callcc][reentrant][multishot]") {
    // A shot that completes inside start() starts the next one further down
    // the same stack, so a long run of them would run out of stack. With a
    // scheduler in rest, each shot completes from the scheduler and the next
    // is started from there, at the same depth every time. The scheduler is
    // taken from the environment, where sync_wait puts its run loop.
    constexpr long shots = 100000;
    auto work = smd::call_cc<long>(
        [](auto /*k*/) { return ex::just(0L); },
        [](auto k, long n) {
            return ex::read_env(ex::get_scheduler) |
                   ex::let_value([k, n](auto sched) {
                       return ex::schedule(sched) | ex::let_value([k, n] {
                                  return k.when(n < shots, n + 1) |
                                         ex::then([n] { return n; });
                              });
                   });
        });
    auto [r] = ex::sync_wait(std::move(work)).value();
    REQUIRE(r == shots);
}

TEST_CASE("each shot has its own stop token", "[callcc][reentrant][cancel]") {
    // The escape that ends one shot requests stop on that shot only.
    std::vector<bool> stop_seen_at_entry;
    auto work = smd::call_cc<int>(
        [](auto k) { return k(0); },
        [&](auto k, int n) {
            return ex::read_env(ex::get_stop_token) |
                   ex::let_value([&, k, n](auto token) {
                       stop_seen_at_entry.push_back(token.stop_requested());
                       return k.when(n < 2, n + 1) |
                              ex::then([n] { return n; });
                   });
        });
    auto [r] = ex::sync_wait(std::move(work)).value();
    REQUIRE(r == 2);
    REQUIRE(stop_seen_at_entry == std::vector<bool>{false, false, false});
}

TEST_CASE("an outer stop request ends the block between shots",
          "[callcc][reentrant][cancel]") {
    // The loop below never stops escaping. The stop request arrives during
    // the shot for n == 5, so no seventh shot is started.
    ex::inplace_stop_source outer;
    int entries = 0;
    auto work = smd::call_cc<int>([](auto /*k*/) { return ex::just(0); },
                                  [&](auto k, int n) {
                                      ++entries;
                                      if (n == 5) {
                                          outer.request_stop();
                                      }
                                      return k.when(true, n + 1) |
                                             ex::then([] { return 0; });
                                  });
    auto stoppable = ex::write_env(
        std::move(work), ex::prop{ex::get_stop_token, outer.get_token()});
    REQUIRE_FALSE(ex::sync_wait(std::move(stoppable)).has_value());
    REQUIRE(entries == 6);
}

// A sender that stays pending until the test completes it from outside.
namespace {
struct manual_gate {
    std::function<void()> open;
    int armed{0};
};

template <class R>
struct gated_op {
    using operation_state_concept = ex::operation_state_tag;
    manual_gate *gate;
    R receiver;

    void start() & noexcept {
        ++gate->armed;
        gate->open = [this] { ex::set_value(std::move(receiver)); };
    }
};

struct gated_sender {
    using sender_concept = ex::sender_tag;
    manual_gate *gate;

    template <typename, typename...>
    static consteval auto get_completion_signatures() noexcept {
        return ex::completion_signatures<ex::set_value_t()>{};
    }
    template <ex::receiver R>
    auto connect(R r) const -> gated_op<R> {
        return {gate, std::move(r)};
    }
    auto get_env() const noexcept -> ex::env<> { return {}; }
};
} // namespace

TEST_CASE("re-entry from a shot that completes after start() has returned",
          "[callcc][reentrant][multishot]") {
    // Each shot waits at the gate. Opening it completes the shot from
    // outside any start(), so the next shot is started from inside the
    // completion of the one it replaces.
    manual_gate gate;
    auto work = smd::call_cc<int>(
        [](auto /*k*/) { return ex::just(0); },
        [&](auto k, int n) {
            return gated_sender{&gate} | ex::let_value([k, n] {
                       return k.when(n < 2, n + 1) |
                              ex::then([n] { return n; });
                   });
        });

    std::optional<int> out;
    bool errored = false;
    bool stopped = false;
    auto op =
        ex::connect(std::move(work), drain_receiver{&out, &errored, &stopped});
    ex::start(op);
    REQUIRE(gate.armed == 1);
    REQUIRE_FALSE(out.has_value());

    gate.open(); // n == 0 escapes with 1
    REQUIRE(gate.armed == 2);
    REQUIRE_FALSE(out.has_value());

    gate.open(); // n == 1 escapes with 2
    REQUIRE(gate.armed == 3);
    REQUIRE_FALSE(out.has_value());

    gate.open(); // n == 2 runs to the end
    REQUIRE(out.has_value());
    REQUIRE(*out == 2);
    REQUIRE_FALSE(errored);
    REQUIRE_FALSE(stopped);
}

TEST_CASE("re-entry from shots that complete on another thread",
          "[callcc][reentrant][multishot]") {
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};

    int entries = 0;
    auto work =
        smd::call_cc<int>([](auto /*k*/) { return ex::just(0); },
                          [&](auto k, int n) {
                              return ex::schedule(loop.get_scheduler()) |
                                     ex::let_value([&, k, n] {
                                         ++entries;
                                         return k.when(n < 100, n + 1) |
                                                ex::then([n] { return n; });
                                     });
                          });
    auto [r] = ex::sync_wait(std::move(work)).value();
    loop.finish();
    worker.join();
    REQUIRE(r == 100);
    REQUIRE(entries == 101);
}

// --- Scheduler affinity. An escape started on another execution agent moves
// the rest of the computation there. ex::affine brings it back to the
// scheduler the block was started on, which for sync_wait is its run loop on
// the calling thread.
TEST_CASE("affine: a one-shot block completes where it was started",
          "[callcc][affine]") {
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};
    const auto here = std::this_thread::get_id();

    auto block = [&] {
        return smd::call_cc<int>([&](auto k) {
            return ex::schedule(loop.get_scheduler()) |
                   ex::let_value([k] { return k(7); });
        });
    };

    std::thread::id plain;
    auto [a] = ex::sync_wait(block() | ex::then([&](int v) {
                                 plain = std::this_thread::get_id();
                                 return v;
                             }))
                   .value();

    std::thread::id affine;
    auto [b] = ex::sync_wait(block() | ex::affine | ex::then([&](int v) {
                                 affine = std::this_thread::get_id();
                                 return v;
                             }))
                   .value();

    loop.finish();
    worker.join();
    REQUIRE(a == 7);
    REQUIRE(b == 7);
    REQUIRE(plain != here);
    REQUIRE(affine == here);
}

TEST_CASE("affine: every shot of a re-entrant block starts where the block "
          "was started",
          "[callcc][affine][reentrant]") {
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};
    const auto here = std::this_thread::get_id();

    // rest is called where its shot is about to be started. Every shot hops
    // to the worker and escapes from there.
    auto block = [&](std::vector<std::thread::id> &entered) {
        return smd::call_cc<int>(
            [&](auto k) {
                return ex::schedule(loop.get_scheduler()) |
                       ex::let_value([k] { return k.when(true, 0); }) |
                       ex::then([] { return -1; });
            },
            [&](auto k, int n) {
                entered.push_back(std::this_thread::get_id());
                return ex::schedule(loop.get_scheduler()) |
                       ex::let_value([k, n] {
                           return k.when(n < 3, n + 1) |
                                  ex::then([n] { return n; });
                       });
            });
    };

    std::vector<std::thread::id> plain;
    std::thread::id plain_end;
    auto [a] = ex::sync_wait(block(plain) | ex::then([&](int v) {
                                 plain_end = std::this_thread::get_id();
                                 return v;
                             }))
                   .value();

    std::vector<std::thread::id> affine;
    std::thread::id affine_end;
    auto [b] = ex::sync_wait(block(affine) | ex::affine | ex::then([&](int v) {
                                 affine_end = std::this_thread::get_id();
                                 return v;
                             }))
                   .value();

    loop.finish();
    worker.join();
    REQUIRE(a == 3);
    REQUIRE(b == 3);
    REQUIRE(plain.size() == 4);
    REQUIRE(affine.size() == 4);
    for (auto id : plain) {
        REQUIRE(id != here);
    }
    REQUIRE(plain_end != here);
    for (auto id : affine) {
        REQUIRE(id == here);
    }
    REQUIRE(affine_end == here);
}

TEST_CASE("affine: a long loop of escapes needs no hop in rest",
          "[callcc][affine][reentrant]") {
    // An escape is not marked as completing where it started, so under
    // affine each re-entry goes through the scheduler and the next shot is
    // started from the run loop, at the same depth every time.
    constexpr long shots = 100000;
    auto work = smd::call_cc<long>([](auto /*k*/) { return ex::just(0L); },
                                   [](auto k, long n) {
                                       return k.when(n < shots, n + 1) |
                                              ex::then([n] { return n; });
                                   }) |
                ex::affine;
    auto [r] = ex::sync_wait(std::move(work)).value();
    REQUIRE(r == shots);
}

namespace {
// Every shot hops to the worker loop and escapes from there. rest records
// where it was called, which is where its shot is about to be started.
ex::task<int> awaits_a_block(ex::run_loop &loop,
                             std::vector<std::thread::id> &entered,
                             std::thread::id &resumed) {
    int v = co_await smd::call_cc<int>(
        [&](auto k) {
            return ex::schedule(loop.get_scheduler()) |
                   ex::let_value([k] { return k.when(true, 0); }) |
                   ex::then([] { return -1; });
        },
        [&](auto k, int n) {
            entered.push_back(std::this_thread::get_id());
            return ex::schedule(loop.get_scheduler()) | ex::let_value([k, n] {
                       return k.when(n < 3, n + 1) |
                              ex::then([n] { return n; });
                   });
        });
    resumed = std::this_thread::get_id();
    co_return v;
}
} // namespace

TEST_CASE("affine: a task affines the block it awaits, shot by shot",
          "[callcc][affine][reentrant]") {
    // A task passes what it awaits through ex::affine, which finds the
    // block's customization. Nothing in the coroutine asks for it.
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};
    const auto here = std::this_thread::get_id();

    std::vector<std::thread::id> entered;
    std::thread::id resumed;
    auto [r] = ex::sync_wait(awaits_a_block(loop, entered, resumed)).value();

    loop.finish();
    worker.join();
    REQUIRE(r == 3);
    REQUIRE(entered.size() == 4);
    for (auto id : entered) {
        REQUIRE(id == here);
    }
    REQUIRE(resumed == here);
}

TEST_CASE("affine: affining a block twice is affining it once",
          "[callcc][affine]") {
    auto one_shot = smd::call_cc<int>([](auto k) { return k(1); });
    static_assert(std::same_as<decltype(one_shot.affine()),
                               decltype(one_shot.affine().affine())>);

    auto reentrant =
        smd::call_cc<int>([](auto /*k*/) { return ex::just(1); },
                          [](auto /*k*/, int n) { return ex::just(n); });
    static_assert(std::same_as<decltype(reentrant.affine()),
                               decltype(reentrant.affine().affine())>);

    auto [r] =
        ex::sync_wait(std::move(reentrant) | ex::affine | ex::affine).value();
    REQUIRE(r == 1);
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
    SECTION("nor is one after a re-entrant block has completed") {
        REQUIRE(ends_the_program([] {
            std::optional<smd::callcc_detail::escape_factory<int>> leaked;
            auto work =
                smd::call_cc<int>([](auto /*k*/) { return ex::just(1); },
                                  [&](auto k, int x) {
                                      leaked = k;
                                      return ex::just(x);
                                  }) |
                ex::let_value([&](int x) { return (*leaked)(x + 1); }) |
                ex::upon_stopped([] { return -1; });
            ex::sync_wait(std::move(work));
        }));
    }
    SECTION("nor is a late k.value") {
        REQUIRE(ends_the_program([] {
            std::optional<smd::callcc_detail::escape_factory<int>> leaked;
            auto work =
                smd::call_cc<int>([&](auto k) {
                    leaked = k;
                    return ex::just(1);
                }) |
                ex::let_value([&](int x) { return leaked->value(x + 1); });
            ex::sync_wait(std::move(work));
        }));
    }
}
#endif

TEST_CASE("value_escape sender values its local receiver and stashes the value",
          "[callcc][value_escape]") {
    int value = 0;
    bool errored = false;
    bool stopped = false;

    using shared_t =
        smd::callcc_detail::call_cc_shared_state<probe_receiver, int>;
    shared_t ss{probe_receiver{&value, &errored, &stopped}};

    smd::callcc_detail::escape_factory<int> factory{&ss};
    auto sndr = factory.value(55);
    STATIC_REQUIRE(ex::sender<decltype(sndr)>);

    bool got_value = false, got_stopped = false;
    auto op =
        ex::connect(std::move(sndr), local_probe{&got_value, &got_stopped});
    ex::start(op);

    REQUIRE(got_value);
    REQUIRE_FALSE(got_stopped);
    REQUIRE(ss.has_escaped());
    REQUIRE(*ss.escape_value == 55);
    REQUIRE(ss.stop_source.stop_requested());
}

TEST_CASE("escape.value(v) works end-to-end through call_cc",
          "[callcc][value_escape]") {
    auto work = smd::call_cc<int>([](auto escape) { return escape.value(42); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 42);
}

TEST_CASE("call_cc_void normal completion", "[callcc][void]") {
    auto work = smd::call_cc_void(
        [](auto /*escape*/) { return ex::just(std::monostate{}); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == std::monostate{});
}

TEST_CASE("call_cc_void escape completion", "[callcc][void]") {
    auto work = smd::call_cc_void([](auto escape) { return escape(); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == std::monostate{});
}

TEST_CASE("call_cc_void: when(true) escapes and skips what follows",
          "[callcc][void][when]") {
    int steps = 0;
    auto work = smd::call_cc_void([&](auto escape) {
        return escape.when(true) | ex::then([&] {
                   ++steps;
                   return std::monostate{};
               });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == std::monostate{});
    REQUIRE(steps == 0);
}

TEST_CASE("call_cc_void: when(false) carries on", "[callcc][void][when]") {
    int steps = 0;
    auto work = smd::call_cc_void([&](auto escape) {
        return escape.when(false) | ex::then([&] {
                   ++steps;
                   return std::monostate{};
               });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == std::monostate{});
    REQUIRE(steps == 1);
}

TEST_CASE("call_cc_void: when is a valid when_all child",
          "[callcc][void][when]") {
    bool sibling_ran = false;
    bool after_ran = false;
    auto work = smd::call_cc_void([&](auto escape) {
        return ex::when_all(ex::just() | ex::then([&] { sibling_ran = true; }),
                            escape.when(true)) |
               ex::then([&] {
                   after_ran = true;
                   return std::monostate{};
               });
    });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == std::monostate{});
    REQUIRE(sibling_ran);
    REQUIRE_FALSE(after_ran);
}

TEST_CASE("call_cc_from deduces ValueType from parameter annotation",
          "[callcc][deduction]") {
    auto work = smd::call_cc_from(
        [](smd::escape_fn<int> escape) { return escape(77); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 77);
}

TEST_CASE("call_cc_from normal completion", "[callcc][deduction]") {
    auto work = smd::call_cc_from(
        [](smd::escape_fn<int> /*escape*/) { return ex::just(10); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 10);
}

// --- The re-entrant block, in the corners the tests above leave out.
TEST_CASE("re-entrant: the first escape in a shot wins",
          "[callcc][reentrant]") {
    int entries = 0;
    auto work = smd::call_cc<int>(
        [](auto k) {
            return ex::when_all(k.when(true, 1), k.when(true, 2)) |
                   ex::then([] { return 0; });
        },
        [&](auto /*k*/, int x) {
            ++entries;
            return ex::just(x);
        });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 1);
    REQUIRE(entries == 1);
}

TEST_CASE("re-entrant: a function that throws is reported through set_error",
          "[callcc][reentrant][error]") {
    SECTION("a body that throws before it returns a sender") {
        bool rest_ran = false;
        auto work = smd::call_cc<int>(
            [](auto /*k*/) -> decltype(ex::just(0)) {
                throw std::runtime_error{"body factory boom"};
            },
            [&](auto /*k*/, int x) {
                rest_ran = true;
                return ex::just(x);
            });
        REQUIRE_THROWS_AS(ex::sync_wait(std::move(work)), std::runtime_error);
        REQUIRE_FALSE(rest_ran);
    }
    SECTION("a rest that throws when it is re-entered") {
        int entries = 0;
        auto work = smd::call_cc<int>(
            [](auto /*k*/) { return ex::just(0); },
            [&](auto k, int n) {
                ++entries;
                if (n == 2) {
                    throw std::runtime_error{"rest boom on re-entry"};
                }
                return k.when(n < 5, n + 1) | ex::then([n] { return n; });
            });
        REQUIRE_THROWS_AS(ex::sync_wait(std::move(work)), std::runtime_error);
        REQUIRE(entries == 3);
    }
}

TEST_CASE("re-entrant: k.value(x) re-enters rest and its own pipeline runs on",
          "[callcc][reentrant][value_escape]") {
    // k.value completes its own receiver with the value, so the stage after
    // it runs. The value that reaches rest is still the escape's.
    bool after = false;
    int entries = 0;
    auto work = smd::call_cc<int>(
        [&](auto k) {
            return k.value(5) | ex::then([&](int x) {
                       after = true;
                       return x * 100;
                   });
        },
        [&](auto /*k*/, int x) {
            ++entries;
            return ex::just(x);
        });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 5);
    REQUIRE(after);
    REQUIRE(entries == 1);
}

TEST_CASE("re-entrant: k.when as a when_all child drives a loop",
          "[callcc][reentrant][when]") {
    int entries = 0;
    auto work = smd::call_cc<int>([](auto /*k*/) { return ex::just(0); },
                                  [&](auto k, int n) {
                                      ++entries;
                                      return ex::when_all(k.when(n < 4, n + 1),
                                                          ex::just(n)) |
                                             ex::then([](int m) { return m; });
                                  });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 4);
    REQUIRE(entries == 5);
}

// --- A value type that can only be moved. k(x), k.when(cond, x) and the
// re-entrant block move the value through. k.value(x) needs it twice, once
// for the block and once for its own receiver, so it needs a copyable type.
TEST_CASE("a move-only value is carried by an escape", "[callcc][move_only]") {
    using ptr = std::unique_ptr<int>;
    SECTION("k(x)") {
        auto work = smd::call_cc<ptr>(
            [](auto k) { return k(std::make_unique<int>(7)); });
        auto [p] = ex::sync_wait(std::move(work)).value();
        REQUIRE(*p == 7);
    }
    SECTION("k.when(cond, x)") {
        auto work = smd::call_cc<ptr>([](auto k) {
            return k.when(true, std::make_unique<int>(7)) |
                   ex::then([] { return ptr{}; });
        });
        auto [p] = ex::sync_wait(std::move(work)).value();
        REQUIRE(*p == 7);
    }
    SECTION("through a re-entered rest") {
        auto work = smd::call_cc<ptr>(
            [](auto /*k*/) { return ex::just(std::make_unique<int>(0)); },
            [](auto k, ptr p) {
                const int n = *p;
                return k.when(n < 3, std::make_unique<int>(n + 1)) |
                       ex::then([n] { return n; });
            });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == 3);
    }
}

// --- Affinity, on the channels and forms the tests above leave out.
TEST_CASE("affine: an error from another thread is delivered where the block "
          "was started",
          "[callcc][affine][error]") {
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};
    const auto here = std::this_thread::get_id();

    auto fails_on_worker = [&] {
        return ex::schedule(loop.get_scheduler()) | ex::let_value([] {
                   return ex::just_error(
                       std::make_error_code(std::errc::invalid_argument));
               });
    };

    SECTION("from the body of a one-shot block") {
        std::thread::id where;
        auto work =
            smd::call_cc<int>([&](auto /*k*/) { return fails_on_worker(); }) |
            ex::affine | ex::upon_error([&](auto /*err*/) {
                where = std::this_thread::get_id();
                return -1;
            });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == -1);
        REQUIRE(where == here);
    }
    SECTION("from the body of a re-entrant block, bypassing rest") {
        std::thread::id where;
        bool rest_ran = false;
        auto work =
            smd::call_cc<int>(
                [&](auto /*k*/) {
                    return fails_on_worker() | ex::then([] { return 0; });
                },
                [&](auto /*k*/, int x) {
                    rest_ran = true;
                    return ex::just(x);
                }) |
            ex::affine | ex::upon_error([&](auto /*err*/) {
                where = std::this_thread::get_id();
                return -1;
            });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == -1);
        REQUIRE_FALSE(rest_ran);
        REQUIRE(where == here);
    }
    SECTION("from a rest") {
        std::thread::id where;
        auto work = smd::call_cc<int>([](auto /*k*/) { return ex::just(0); },
                                      [&](auto /*k*/, int) {
                                          return fails_on_worker() |
                                                 ex::then([] { return 0; });
                                      }) |
                    ex::affine | ex::upon_error([&](auto /*err*/) {
                        where = std::this_thread::get_id();
                        return -1;
                    });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == -1);
        REQUIRE(where == here);
    }

    loop.finish();
    worker.join();
}

TEST_CASE("affine: an outer stop request still ends the block between shots",
          "[callcc][affine][reentrant][cancel]") {
    ex::inplace_stop_source outer;
    int entries = 0;
    auto work = smd::call_cc<int>([](auto /*k*/) { return ex::just(0); },
                                  [&](auto k, int n) {
                                      ++entries;
                                      if (n == 5) {
                                          outer.request_stop();
                                      }
                                      return k.when(true, n + 1) |
                                             ex::then([] { return 0; });
                                  }) |
                ex::affine;
    auto stoppable = ex::write_env(
        std::move(work), ex::prop{ex::get_stop_token, outer.get_token()});
    REQUIRE_FALSE(ex::sync_wait(std::move(stoppable)).has_value());
    REQUIRE(entries == 6);
}

TEST_CASE("affine: call_cc_void and k.value are affined like any block",
          "[callcc][affine]") {
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};
    const auto here = std::this_thread::get_id();

    SECTION("call_cc_void") {
        std::thread::id where;
        auto work = smd::call_cc_void([&](auto escape) {
                        return ex::schedule(loop.get_scheduler()) |
                               ex::let_value([escape] { return escape(); });
                    }) |
                    ex::affine | ex::then([&](std::monostate) {
                        where = std::this_thread::get_id();
                    });
        REQUIRE(ex::sync_wait(std::move(work)).has_value());
        REQUIRE(where == here);
    }
    SECTION("k.value") {
        std::thread::id where;
        auto work = smd::call_cc<int>([&](auto k) {
                        return ex::schedule(loop.get_scheduler()) |
                               ex::let_value([k] { return k.value(9); });
                    }) |
                    ex::affine | ex::then([&](int v) {
                        where = std::this_thread::get_id();
                        return v;
                    });
        auto [v] = ex::sync_wait(std::move(work)).value();
        REQUIRE(v == 9);
        REQUIRE(where == here);
    }

    loop.finish();
    worker.join();
}

TEST_CASE("affine: an lvalue block is copied, and both run",
          "[callcc][affine]") {
    auto one_shot = smd::call_cc<int>([](auto k) { return k(1); });
    auto one_shot_affine = one_shot.affine();
    auto [a] = ex::sync_wait(std::move(one_shot)).value();
    auto [b] = ex::sync_wait(std::move(one_shot_affine)).value();
    REQUIRE(a == 1);
    REQUIRE(b == 1);

    auto reentrant = smd::call_cc<int>([](auto /*k*/) { return ex::just(0); },
                                       [](auto k, int n) {
                                           return k.when(n < 3, n + 1) |
                                                  ex::then([n] { return n; });
                                       });
    auto reentrant_affine = reentrant.affine();
    auto [c] = ex::sync_wait(std::move(reentrant)).value();
    auto [d] = ex::sync_wait(std::move(reentrant_affine)).value();
    REQUIRE(c == 3);
    REQUIRE(d == 3);
}

// --- Coroutines. A task body reads like the Haskell do-block: an escape is
// awaited, and the coroutine is abandoned when it is taken.
namespace {
ex::task<int> awaits_an_escape(smd::escape_fn<int> k, bool &after) {
    co_await k(7);
    after = true;
    co_return 0;
}

// safeDouble n = callCC $ \k -> do { when (n < 0) (k (-1)); return (n * 2) }
ex::task<int> safe_double_body(smd::escape_fn<int> k, int n) {
    co_await k.when(n < 0, -1);
    co_return n * 2;
}

ex::task<int> awaits_a_one_shot_block(ex::run_loop &loop,
                                      std::thread::id &resumed) {
    int v = co_await smd::call_cc<int>([&](auto k) {
        return ex::schedule(loop.get_scheduler()) |
               ex::let_value([k] { return k(7); });
    });
    resumed = std::this_thread::get_id();
    co_return v;
}

// A loop written as a coroutine rest: each pass awaits the jump back.
ex::task<int> counts_up(smd::escape_fn<int> k, int n, int &passes) {
    ++passes;
    co_await k.when(n < 3, n + 1);
    co_return n;
}
} // namespace

TEST_CASE("task: an escape awaited in a coroutine body abandons the coroutine",
          "[callcc][task]") {
    bool after = false;
    auto work =
        smd::call_cc<int>([&](auto k) { return awaits_an_escape(k, after); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 7);
    REQUIRE_FALSE(after);
}

TEST_CASE("task: when cond (k x) awaited in a coroutine body",
          "[callcc][task][when]") {
    auto safe_double = [](int n) {
        return smd::call_cc<int>(
            [n](auto k) { return safe_double_body(k, n); });
    };
    auto [a] = ex::sync_wait(safe_double(21)).value();
    auto [b] = ex::sync_wait(safe_double(-5)).value();
    REQUIRE(a == 42);
    REQUIRE(b == -1);
}

TEST_CASE("task: a one-shot block awaited in a task resumes the task where "
          "it was",
          "[callcc][task][affine]") {
    ex::run_loop loop;
    std::thread worker{[&] { loop.run(); }};
    const auto here = std::this_thread::get_id();

    std::thread::id resumed;
    auto [v] = ex::sync_wait(awaits_a_one_shot_block(loop, resumed)).value();

    loop.finish();
    worker.join();
    REQUIRE(v == 7);
    REQUIRE(resumed == here);
}

TEST_CASE("task: a coroutine as rest is re-entered as a new coroutine",
          "[callcc][task][reentrant]") {
    int passes = 0;
    auto work = smd::call_cc<int>(
        [](auto /*k*/) { return ex::just(0); },
        [&](auto k, int n) { return counts_up(k, n, passes); });
    auto [v] = ex::sync_wait(std::move(work)).value();
    REQUIRE(v == 3);
    REQUIRE(passes == 4);
}
