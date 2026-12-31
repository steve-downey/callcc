// callcc_exception.cpp                                               -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// Classic callCC use #2: EXCEPTION-LIKE NON-LOCAL EXIT.
//
// Before structured exceptions, callCC was the standard way to model
// throw/catch: the `call_cc` boundary is the `catch`, and invoking the escape
// is the `throw` — it abandons the local continuation and jumps to the
// boundary with a recovery value.
//
// The escape is taken *conditionally*, and there are two ways to say that.
//
// The first is Haskell's `when`:
//
//     safeDouble n = callCC $ \raise -> do
//         when (n < 0) (raise (-1))
//         return (n * 2)
//
// `raise.when(cond, v)` is that line. It escapes if `cond` holds and
// otherwise completes with no value, so the pipeline carries on.
//
// The second lets a real C++ exception make the decision. A stage throws on
// bad input, `let_error` is the handler, and the handler escapes with the
// recovery value. On good input the value channel flows through untouched.

#include <smd/callcc/call_cc.hpp>

#include <beman/execution/execution.hpp>

#include <exception>
#include <print>
#include <stdexcept>

namespace ex = ::beman::execution;

// when (n < 0) (raise (-1)); return (n * 2)
// c5c16274-e079-450b-9aa1-55f276d6b01a
int safe_double(int n) {
    auto work = smd::call_cc<int>([n](auto raise) {
        return raise.when(n < 0, -1) | ex::then([n] { return n * 2; });
    });
    auto [result] = ex::sync_wait(std::move(work)).value();
    return result;
}
// c5c16274-e079-450b-9aa1-55f276d6b01a end

// The same function with a thrown exception as the condition.
int safe_double_catching(int n) {
    auto work = smd::call_cc<int>([n](auto raise) {
        return ex::just(n) |
               ex::then([](int x) -> int {
                   if (x < 0) {
                       throw std::domain_error{"negative input"};
                   }
                   return x * 2;
               })
               // `let_error` is the handler; raising escapes to the boundary.
               |
               ex::let_error([raise](std::exception_ptr) { return raise(-1); });
    });
    auto [result] = ex::sync_wait(std::move(work)).value();
    return result;
}

int main() {
    std::println("safe_double(21)  = {}", safe_double(21)); // 42 (ran on)
    std::println("safe_double(-5)  = {}", safe_double(-5)); // -1 (escaped)
    std::println("safe_double(0)   = {}", safe_double(0));  // 0  (ran on)

    std::println("safe_double_catching(21) = {}",
                 safe_double_catching(21)); // 42 (value path)
    std::println("safe_double_catching(-5) = {}",
                 safe_double_catching(-5)); // -1 (escaped)
}
