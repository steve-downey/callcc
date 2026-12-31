// callcc_reentry.cpp                                                 -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// Classic callCC use #4: RE-ENTERING THE CONTINUATION.
//
// In Haskell the captured continuation is an ordinary function. It can be
// kept after the block has returned and called again, and each call runs the
// rest of the computation again. That is how callCC makes a loop out of
// nothing but a jump:
//
//     do (n, again) <- label 0
//        liftIO (print n)
//        when (n < 3) (again (n + 1))
//        return n
//
// A receiver can be completed only once, so the one-argument `call_cc` cannot
// do this. The two-argument form is given the rest of the computation as a
// function, `rest(k, x)`, and a function can be called again. Each time `k`
// is started, what is running is stopped and drained, and `rest(k, x)` is
// connected as a new operation state in the place of the old one.

#include <smd/callcc/call_cc.hpp>

#include <beman/execution/execution.hpp>

#include <exception>
#include <print>
#include <stdexcept>

namespace ex = ::beman::execution;

// The loop above. The body supplies the first n. Each pass prints n, and
// either jumps back with n + 1 or falls through with n.
// 266cb577-f932-44a0-a4a3-e7f4f0d6201b
int count_to_three() {
    auto work = smd::call_cc<int>([](auto /*again*/) { return ex::just(0); },
                                  [](auto again, int n) {
                                      std::println("  pass {}", n);
                                      return again.when(n < 3, n + 1) |
                                             ex::then([n] { return n; });
                                  });
    auto [result] = ex::sync_wait(std::move(work)).value();
    return result;
}
// 266cb577-f932-44a0-a4a3-e7f4f0d6201b end

// Retry. `fetch` fails on its first two attempts. The handler for the failure
// jumps back to the top with the next attempt number, and the attempt that
// succeeds falls through with its value.
// bcdc0662-0977-4914-945e-3f30499c49d8
int fetch_with_retry() {
    auto fetch = [](int attempt) {
        return ex::just(attempt) | ex::then([](int a) -> int {
                   if (a < 3) {
                       std::println("  attempt {} failed", a);
                       throw std::runtime_error{"not yet"};
                   }
                   std::println("  attempt {} succeeded", a);
                   return a * 100;
               });
    };
    auto work = smd::call_cc<int>(
        [](auto /*retry*/) { return ex::just(1); },
        [fetch](auto retry, int attempt) {
            return fetch(attempt) |
                   ex::let_error([retry, attempt](std::exception_ptr) {
                       return retry(attempt + 1);
                   });
        });
    auto [result] = ex::sync_wait(std::move(work)).value();
    return result;
}
// bcdc0662-0977-4914-945e-3f30499c49d8 end

int main() {
    std::println("count_to_three:");
    std::println("  result = {}", count_to_three()); // 3, after passes 0..3

    std::println("fetch_with_retry:");
    std::println("  result = {}", fetch_with_retry()); // 300, on attempt 3
}
