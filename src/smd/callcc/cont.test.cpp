// src/smd/callcc/cont.test.cpp                                       -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include <smd/callcc/cont.test.hpp>
#include <smd/callcc/cont.test.hpp> // re-inclusion / idempotency check

#include <smd/callcc/call_cc.hpp>

#include <catch2/catch_test_macros.hpp>

#include <concepts>
#include <utility>

namespace ex = ::beman::execution;
namespace ct = ::smd::cont;

TEST_CASE("cont: header is idempotent", "[cont][scaffold]") {
    // Bootstrap: passes if the file compiles and links.
    REQUIRE(true);
}

namespace {
// A sender that counts how many operation states are made from it and how
// many of those are started. It completes with no values.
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
auto value_of(const ct::cont_t<M> &m) {
    auto [v] = ex::sync_wait(ct::eval(m)).value();
    return v;
}

const auto add_one = [](int x) { return ct::pure(x + 1); };
const auto twice = [](int x) { return ct::pure(x * 2); };
} // namespace

TEST_CASE("cont: the monad laws", "[cont][law]") {
    SECTION("return a >>= g = g a") {
        REQUIRE(value_of(ct::bind(ct::pure(3), add_one)) ==
                value_of(add_one(3)));
    }
    SECTION("m >>= return = m") {
        auto m = ct::lift(ex::just(3));
        REQUIRE(value_of(ct::bind(m, [](int x) { return ct::pure(x); })) ==
                value_of(m));
    }
    SECTION("(m >>= g) >>= h = m >>= (\\x -> g x >>= h)") {
        auto m = ct::lift(ex::just(3));
        auto left = ct::bind(ct::bind(m, add_one), twice);
        auto right =
            ct::bind(m, [](int x) { return ct::bind(add_one(x), twice); });
        REQUIRE(value_of(left) == 8);
        REQUIRE(value_of(right) == 8);
    }
}

TEST_CASE("cont: lift runs a sender and passes its values on", "[cont][lift]") {
    auto m = ct::bind(ct::lift(ex::just(20, 1)),
                      [](int a, int b) { return ct::pure(a + b); });
    REQUIRE(value_of(m) == 21);
}

TEST_CASE("cont: the callCC equations", "[cont][law]") {
    SECTION("callCC (\\_ -> m) = m") {
        REQUIRE(value_of(ct::call_cc(
                    [](auto /*k*/) { return ct::pure(42); })) == 42);
    }
    SECTION("callCC (\\k -> k x) = return x") {
        REQUIRE(value_of(ct::call_cc([](auto k) { return k(7); })) == 7);
    }
    SECTION("callCC (\\k -> k x >>= g) = return x") {
        bool g_ran = false;
        auto m = ct::call_cc([&](auto k) {
            return ct::bind(k(7), [&](int x) {
                g_ran = true;
                return ct::pure(x + 1);
            });
        });
        REQUIRE(value_of(m) == 7);
        REQUIRE_FALSE(g_ran);
    }
    SECTION("callCC (\\k -> m >>= k) = m") {
        auto m = ct::call_cc([](auto k) {
            return ct::bind(ct::lift(ex::just(21)),
                            [k](int x) { return k(x); });
        });
        REQUIRE(value_of(m) == 21);
    }
    SECTION("an outer k abandons every block inside it") {
        // callCC (\k1 -> callCC (\_ -> k1 5) >>= g) = return 5
        auto m = ct::call_cc([](auto k1) {
            return ct::bind(ct::call_cc([k1](auto /*k2*/) { return k1(5); }),
                            add_one);
        });
        REQUIRE(value_of(m) == 5);
    }
    SECTION("an inner k returns only from its own block") {
        // callCC (\_ -> callCC (\k2 -> k2 5) >>= g) = g 5
        auto m = ct::call_cc([](auto /*k1*/) {
            return ct::bind(ct::call_cc([](auto k2) { return k2(5); }),
                            add_one);
        });
        REQUIRE(value_of(m) == 6);
    }
}

TEST_CASE("cont: an abandoned continuation owns no operation state",
          "[cont][abandon]") {
    // The continuation after k x holds a sender. It is never called, so the
    // sender is never made, never connected, and there is nothing to drain.
    counters abandoned;
    auto m = ct::call_cc([&](auto k) {
        return ct::bind(k(7), [&](int x) {
            return ct::bind(ct::lift(counting_sender{&abandoned}),
                            [x] { return ct::pure(x); });
        });
    });
    REQUIRE(value_of(m) == 7);
    REQUIRE(abandoned.connects == 0);
    REQUIRE(abandoned.starts == 0);
}

TEST_CASE("cont: re-entering a continuation makes a new operation state",
          "[cont][multishot]") {
    // (let ((k (call/cc (lambda (k) k))))
    //   (if (procedure? k) (k 5) k))
    //
    // The block returns its own continuation as its value. The code after
    // the block calls it with 5, which runs the code after the block a
    // second time, now with 5. `if constexpr` plays `procedure?`.
    counters rest;
    int entries = 0;
    auto m =
        ct::bind(ct::call_cc([](auto k) { return ct::pure(k); }), [&](auto v) {
            ++entries;
            return ct::bind(ct::lift(counting_sender{&rest}), [v] {
                if constexpr (std::integral<decltype(v)>) {
                    return ct::pure(v);
                } else {
                    return v(5);
                }
            });
        });
    REQUIRE(value_of(m) == 5);
    REQUIRE(entries == 2);       // the rest of the computation ran twice
    REQUIRE(rest.connects == 2); // each time as its own operation state
    REQUIRE(rest.starts == 2);
}

TEST_CASE("cont: a continuation can be called twice by one computation",
          "[cont][multishot]") {
    // ContT $ \c -> liftA2 (,) (c 1) (c 2)
    counters rest;
    auto both = ct::cont_t{[](auto c) { return ex::when_all(c(1), c(2)); }};
    auto m = ct::bind(both, [&](int x) {
        return ct::bind(ct::lift(counting_sender{&rest}),
                        [x] { return ct::pure(x * 10); });
    });
    auto [a, b] = ex::sync_wait(ct::eval(m)).value();
    REQUIRE(a == 10);
    REQUIRE(b == 20);
    REQUIRE(rest.connects == 2);
    REQUIRE(rest.starts == 2);
}

TEST_CASE("cont: a computation can be run more than once",
          "[cont][multishot]") {
    counters n;
    auto m =
        ct::bind(ct::lift(counting_sender{&n}), [] { return ct::pure(1); });
    REQUIRE(value_of(m) == 1);
    REQUIRE(value_of(m) == 1);
    REQUIRE(n.connects == 2);
    REQUIRE(n.starts == 2);
}

TEST_CASE("cont: a one-shot call_cc block lifts into a computation",
          "[cont][bridge]") {
    auto block = smd::call_cc<int>(
        [](auto k) { return k.when(true, 20) | ex::then([] { return 0; }); });
    auto m = ct::bind(ct::lift(std::move(block)), add_one);
    REQUIRE(value_of(m) == 21);
}
