// upstream-reports/affine-invalid-start-scheduler.cpp               -*-C++-*-
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// A start scheduler that lacks the forward-progress query is not a
// beman::execution::scheduler. `sender | affine` still compiles against it,
// and does not reschedule.
#include <beman/execution/execution.hpp>
#include <cstdio>
#include <type_traits>
#include <utility>

namespace ex = beman::execution;

struct counting_scheduler {
    using scheduler_concept = ex::scheduler_tag;
    int *hops;

    struct env {
        int *hops;
        auto query(const ex::get_completion_scheduler_t<ex::set_value_t> &,
                   const auto &...) const noexcept -> counting_scheduler {
            return {hops};
        }
    };
    template <ex::receiver R>
    struct state {
        using operation_state_concept = ex::operation_state_tag;
        std::remove_cvref_t<R> rcvr;
        int *hops;
        void start() & noexcept {
            ++*hops;
            ex::set_value(std::move(rcvr));
        }
    };
    struct sender {
        using sender_concept = ex::sender_tag;
        using completion_signatures =
            ex::completion_signatures<ex::set_value_t()>;
        int *hops;
        template <typename...>
        static consteval auto get_completion_signatures() noexcept
            -> completion_signatures {
            return {};
        }
        auto get_env() const noexcept -> env { return {hops}; }
        template <ex::receiver R>
        auto connect(R &&r) const -> state<R> {
            return {std::forward<R>(r), hops};
        }
    };
    auto schedule() const noexcept -> sender { return {hops}; }
#ifdef WITH_FORWARD_PROGRESS_QUERY
    static auto query(ex::get_forward_progress_guarantee_t) noexcept
        -> ex::forward_progress_guarantee {
        return ex::forward_progress_guarantee::weakly_parallel;
    }
#endif
    bool operator==(const counting_scheduler &) const = default;
};

struct receiver {
    using receiver_concept = ex::receiver_tag;
    int *hops;
    int *result;
    struct env_t {
        int *hops;
        auto query(const ex::get_start_scheduler_t &) const noexcept
            -> counting_scheduler {
            return {hops};
        }
        auto query(const ex::get_scheduler_t &) const noexcept
            -> counting_scheduler {
            return {hops};
        }
    };
    auto get_env() const noexcept -> env_t { return {hops}; }
    void set_value(int v) && noexcept { *result = v; }
    void set_error(auto &&) && noexcept {}
    void set_stopped() && noexcept {}
};

int main() {
    int elsewhere = 0;
    int hops = 0;
    int result = 0;
    // The work finishes on another scheduler, so affine has to bring it back.
    auto work = ex::schedule(counting_scheduler{&elsewhere}) |
                ex::then([] { return 2; }) | ex::affine;
    auto op = ex::connect(std::move(work), receiver{&hops, &result});
    ex::start(op);
    std::printf("scheduler concept satisfied: %d, result %d, hops on the start "
                "scheduler: %d\n",
                int(ex::scheduler<counting_scheduler>), result, hops);
}
