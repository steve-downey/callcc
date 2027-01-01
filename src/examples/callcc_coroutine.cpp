// callcc_coroutine.cpp                                               -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// Classic callCC use #5: THE DO-BLOCK.
//
// A Haskell callCC block is usually written in do-notation:
//
//     safeDouble n = callCC $ \k -> do
//         when (n < 0) (k (-1))
//         return (n * 2)
//
// A coroutine task is how a do-block over senders is written in C++: each
// `co_await` is a bind. An escape is a sender, so it can be awaited. When an
// awaited escape is taken, the coroutine is abandoned at that `co_await`: the
// task completes stopped, its frame is destroyed, and the block delivers the
// escaped value.
//
// A task passes whatever it awaits through ex::affine, and both call_cc
// blocks customize ex::affine. A block awaited in a task therefore resumes
// the task on the task's own scheduler, whichever thread the escape was
// taken on.

#include <smd/callcc/call_cc.hpp>

#include <beman/execution/execution.hpp>

#include <print>

namespace ex = ::beman::execution;

// The do-block above. `co_await k.when(cond, x)` is `when cond (k x)`.
// 0b8d5c2e-6f1a-4e0b-9d3c-5a7e2f4b1c90
ex::task<int> safe_double_body(smd::escape_fn<int> k, int n) {
    co_await k.when(n < 0, -1);
    co_return n * 2;
}

int safe_double(int n) {
    auto work =
        smd::call_cc<int>([n](auto k) { return safe_double_body(k, n); });
    auto [result] = ex::sync_wait(std::move(work)).value();
    return result;
}
// 0b8d5c2e-6f1a-4e0b-9d3c-5a7e2f4b1c90 end

// A loop. The rest of the computation is a coroutine, and jumping back into
// it runs a new coroutine in the place of the one that jumped.
// 4c1e7a90-3b52-4d68-8f0e-a2d9c6b31e57
ex::task<int> one_pass(smd::escape_fn<int> again, int n) {
    std::println("  pass {}", n);
    co_await again.when(n < 3, n + 1);
    co_return n;
}

int count_to_three() {
    auto work =
        smd::call_cc<int>([](auto /*again*/) { return ex::just(0); },
                          [](auto again, int n) { return one_pass(again, n); });
    auto [result] = ex::sync_wait(std::move(work)).value();
    return result;
}
// 4c1e7a90-3b52-4d68-8f0e-a2d9c6b31e57 end

// A block awaited from inside a task. Nothing here asks for affinity: the
// task applies it, and the block passes it on to its body.
ex::task<int> doubled_twice(int n) {
    const int once = co_await smd::call_cc<int>(
        [n](auto k) { return safe_double_body(k, n); });
    co_return once < 0 ? once : once * 2;
}

int main() {
    std::println("safe_double:");
    std::println("  safe_double(21) = {}", safe_double(21)); // 42
    std::println("  safe_double(-5) = {}", safe_double(-5)); // -1

    std::println("count_to_three:");
    std::println("  result = {}", count_to_three()); // 3, after passes 0..3

    std::println("doubled_twice:");
    auto [a] = ex::sync_wait(doubled_twice(10)).value();
    auto [b] = ex::sync_wait(doubled_twice(-1)).value();
    std::println("  doubled_twice(10) = {}", a); // 40
    std::println("  doubled_twice(-1) = {}", b); // -1
}
