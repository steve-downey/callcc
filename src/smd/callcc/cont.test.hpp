// src/smd/callcc/cont.test.hpp                                       -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
// A test oracle: the continuation monad over senders. It is Haskell's
// ContT r m a with "sender" for m, each definition transcribed from the
// Haskell one written next to it. The test drivers use it to say what a
// callCC program means, and check smd::call_cc against that. It is not part
// of the library's interface and is not installed.
//
//     newtype ContT r m a = ContT { runContT :: (a -> m r) -> m r }
//
// A computation here is a function from a continuation to a sender, and a
// continuation is a function from a value to a sender. That is what
// let_value takes as its argument. Because the continuation is a function
// and not a receiver, it can be called any number of times. Each call
// returns a new sender, and connecting that sender creates a new operation
// state. A continuation that is abandoned has not been connected, so it
// owns no operation state and there is nothing to stop or drain.
//
// What the oracle cannot do is the reason it is only an oracle. Two
// branches that are different computations are different types, so it has
// no conditional. A continuation re-entered with a value of the same type
// nests an operation state inside itself, which is a recursive type, so it
// has no loop.
//
// Requirements. A computation, a continuation, and every value passed
// through them must be copyable: running a computation copies what it
// captured into the sender it returns, which is what lets it be run again.
#ifndef INCLUDED_SMD_CALLCC_CONT_TEST
#define INCLUDED_SMD_CALLCC_CONT_TEST

#include <beman/execution/execution.hpp>

#include <utility>

namespace smd {

namespace ex = ::beman::execution;

namespace cont {

// A ContT computation. `Run` is callable with a continuation `c`, a copyable
// callable from the computation's value to a sender, and returns a sender.
template <class Run>
struct cont_t {
    Run run_;

    // runContT m c
    template <class C>
    auto operator()(C c) const;
};

template <class Run>
cont_t(Run) -> cont_t<Run>;

// return x = ContT $ \c -> c x
template <class... X>
auto pure(X... x);

// lift m = ContT (m >>=)
template <ex::sender S>
auto lift(S s);

// m >>= g = ContT $ \c -> runContT m (\a -> runContT (g a) c)
template <class M, class G>
auto bind(cont_t<M> m, G g);

// callCC f = ContT $ \c -> runContT (f (\x -> ContT $ \_ -> c x)) c
template <class F>
auto call_cc(F f);

// runContT m c
template <class M, class C>
auto run(const cont_t<M> &m, C c);

// evalContT m = runContT m return
template <class M>
auto eval(const cont_t<M> &m);

} // namespace cont
} // namespace smd

template <class Run>
template <class C>
auto smd::cont::cont_t<Run>::operator()(C c) const {
    return run_(std::move(c));
}

template <class... X>
auto smd::cont::pure(X... x) {
    return cont_t{[... x = std::move(x)](auto c) { return c(x...); }};
}

template <smd::ex::sender S>
auto smd::cont::lift(S s) {
    return cont_t{
        [s = std::move(s)](auto c) { return s | ex::let_value(std::move(c)); }};
}

template <class M, class G>
auto smd::cont::bind(cont_t<M> m, G g) {
    return cont_t{[m = std::move(m), g = std::move(g)](auto c) {
        return m([g, c = std::move(c)](auto &&...a) {
            return g(std::forward<decltype(a)>(a)...)(c);
        });
    }};
}

template <class F>
auto smd::cont::call_cc(F f) {
    return cont_t{[f = std::move(f)](auto c) {
        // k x discards the continuation it is run with and calls c instead.
        // Nothing has been connected for the discarded one.
        auto k = [c](auto... x) {
            return cont_t{
                [c, ... x = std::move(x)](const auto &) { return c(x...); }};
        };
        return f(std::move(k))(std::move(c));
    }};
}

template <class M, class C>
auto smd::cont::run(const cont_t<M> &m, C c) {
    return m(std::move(c));
}

template <class M>
auto smd::cont::eval(const cont_t<M> &m) {
    return m(
        [](auto &&...a) { return ex::just(std::forward<decltype(a)>(a)...); });
}

#endif // INCLUDED_SMD_CALLCC_CONT_TEST
