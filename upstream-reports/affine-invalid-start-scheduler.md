# `sender | affine` compiles and does not reschedule when the start scheduler is not a `scheduler`

If `get_start_scheduler(env)` returns a type that does not model `beman::execution::scheduler`, `sender | affine` still compiles and connects, and the result completes wherever the child completed.
I expected a compile-time diagnostic; `infallible_scheduler_error` looks as if it was meant to be one.

I hit this with a scheduler that had no `get_forward_progress_guarantee` query, which is enough to fail the `scheduler` concept here.

Reproduction: `affine-invalid-start-scheduler.cpp`, attached.
It has a scheduler that counts its uses, a receiver whose environment returns that scheduler for `get_start_scheduler`, and work that finishes on a second instance of the scheduler, so `affine` has to bring it back.

```
$ g++-15 -std=c++23 -I include affine-invalid-start-scheduler.cpp && ./a.out
scheduler concept satisfied: 0, result 2, hops on the start scheduler: 0

$ g++-15 -std=c++23 -DWITH_FORWARD_PROGRESS_QUERY -I include affine-invalid-start-scheduler.cpp && ./a.out
scheduler concept satisfied: 1, result 2, hops on the start scheduler: 1
```

clang 21 gives the same two lines.
This is at `52335a9e`.

What I think happens: `affine_t::transform_sender` is constrained on `nested_sender_has_affine<Sender> || infallible_scheduler<...>`.
When the constraint fails, no transformation is selected, and the untransformed `affine` sender falls back to the default `basic_sender` behaviour, which forwards the child's completions.
So the adaptor turns into a pass-through.

A second, smaller question from the same program.
`get_forward_progress_guarantee` here requires the scheduler to have the query, and `scheduler` requires `get_forward_progress_guarantee(sched)` to be valid.
As I read [exec.get.fwd.progress], the query defaults to `forward_progress_guarantee::weakly_parallel` when the scheduler has no such member.
If that is still the wording, a scheduler without the query should model `scheduler`.
