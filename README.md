# Sender CallCC

[![OpenSSF Baseline](https://www.bestpractices.dev/projects/12577/baseline)](https://www.bestpractices.dev/projects/12577)

This project implements `call_cc` — **call-with-current-continuation** — as a
C++26 `std::execution` (P2300) sender adaptor, built directly on
[`beman::execution`](https://github.com/bemanproject/execution).

## What callCC is

`callCC` captures *the current continuation* — "the rest of the computation" —
and hands it to your code as a first-class **escape function**. Calling that
escape abandons whatever work would normally have followed and resumes at the
point where the continuation was captured, carrying along the value you passed.
It is the most general of the classical control operators: early return,
exceptions, generators, coroutines, and backtracking are all special cases of
it. It comes from Scheme (`call/cc`); in Haskell it is the cornerstone of the
continuation monad:

```haskell
callCC :: ((a -> ContT r m b) -> ContT r m a) -> ContT r m a
```

Senders and receivers *are* continuation-passing style — a receiver is the
continuation a sender will eventually invoke — so there is a natural
isomorphism between the continuation monad and the sender/receiver model. That
correspondence is what makes a sender-based `call_cc` possible at all. The
long-form derivation in `docs/` is an AI-generated research report; I used it to
explore the theory and sharpen the plan before writing the code, not as a spec
the code was checked against. Read it as background, not gospel.
It covers only the escape-only form.
The re-entrant form, scheduler affinity and the coroutine use came later, and this README and the comments in `call_cc.hpp` are where they are described.

## What it can be used for

- **Early return** from the middle of an asynchronous pipeline.
- **Exception-style non-local exit**: the `call_cc` boundary is the `catch`,
  invoking the escape is the `throw`.
- **Multi-level break**: jump straight out of a deeply nested composition,
  skipping every intervening stage.
- **Loops and retry**: jump back into the continuation and run it again.
  This takes the two-argument form, for the reason in the next section.
- **Do-blocks**: write the body as a coroutine and `co_await` the escape, as a Haskell `callCC` block is written in do-notation.

## Which continuation

Haskell defines `callCC` for `ContT r m a`, which is `(a -> m r) -> m r`:

```haskell
callCC f = ContT $ \c -> runContT (f (\x -> ContT $ \_ -> c x)) c
```

`c` is the continuation of the whole block.
`k x` discards its own continuation, the `\_`, and calls `c` in its place.
`c` is an ordinary function, so `k` can be kept and called again, and each call runs the rest of the computation again.
Haskell's `callCC` is multi-shot.
What separates it from Scheme's `call/cc` is that `c` is delimited: it is the rest of the computation up to `runContT`, it returns, and `r` is the type of what it returns.

A sender expression has two things that can stand for `c`, and `call_cc` has a form for each.

**The receiver: `smd::call_cc<V>(body)`.**
Read `start(connect(m, c))` as `runContT m c`.
A receiver is completed exactly once, so it is a continuation that has to be used linearly, and this form is `callCC` with `c` used that way.
`k(x)` can only escape, and only once.
It also cannot drop its local continuation the way Haskell does, because that continuation is a receiver inside a started operation, and a started operation has to complete.
The escape completes its local receiver with `set_stopped`, the rest of the body is asked to stop, and the block delivers `x` when the body has drained.

**The function given to `let_value`: `smd::call_cc<V>(body, rest)`.**
In `m | let_value(rest)`, `rest` is a function from a value to a sender, and a function can be called again.
This form is `callCC body >>= rest`, with `k` also passed to `rest`, which is how a Haskell program reaches `k` once the block has returned.
`body(k)` runs first, its value or the value of an escape goes to `rest(k, x)`, and the block completes as that sender does.
`k` is still abortive.
An escape stops and drains whatever is running, and then `rest(k, x)` is connected as a new operation state in the storage the old one occupied.
Every `rest(k, x)` has the same type, so a re-entered continuation replaces the one before it, and a loop allocates nothing.

| | `call_cc<V>(body)` | `call_cc<V>(body, rest)` |
|---|---|---|
| The continuation is | the receiver | `rest`, a function returning a sender |
| `k` can be started | once | any number of times, from `body` or from `rest` |
| An escape with `x` | delivers `x` to the receiver | runs `rest(k, x)` as a new operation state |
| The block completes with | `x`, or what `body` completes with | what `rest` completes with |

The test drivers name the Haskell equation each test checks.
`cont.test.hpp` transcribes `ContT` over senders as a test oracle, and where it can express the program the tests run both and compare.

## What this implementation does

`smd::call_cc<ValueType>(f)` returns a sender. `f` is invoked with an **escape
factory**; calling `escape(v)` yields a sender that, when started anywhere in
your graph, performs the early exit and makes the whole `call_cc` block complete
with `v`.
`escape.when(cond, v)` is Haskell's `when cond (escape v)`: it escapes if `cond` holds, and otherwise completes with no value so the pipeline carries on.
`smd::call_cc<ValueType>(f, rest)` is the re-entrant form described above.
Concretely it:

- is built **directly on `beman::execution`** and keeps its internals in the
  ADL-isolated `smd::callcc_detail`;
- uses **drain-then-complete** semantics: an escape stashes its value and issues
  a cooperative stop request to the abandoned inner work, and the block
  completes only once that inner operation has actually drained — so the
  operation-state tree is never torn down while work is still in flight (no
  use-after-free);
- **derives its completion signatures from the inner sender** (unioned with the
  escape's `set_value_t(ValueType)` and a `set_error_t(exception_ptr)` for a
  throwing factory/connect), so it reports what it can really complete with;
- reports a throwing user factory or `connect` through `set_error` rather than
  terminating; and
- allocates nothing on the heap (the shared state lives by value in the
  operation state).

## Scheduler affinity

A block completes wherever its body finishes draining.
An escape started on another execution agent therefore moves everything after the block to that agent.
In the two-argument form it moves every later `rest` there as well, because a shot is started where the shot before it completed.

`ex::affine` adapts a sender to complete on the scheduler it was started on, the one the receiver's environment reports through `get_start_scheduler`.
Both forms of `call_cc` customize it:

```cpp
smd::call_cc<int>(body, rest) | ex::affine
```

A block completes where its last shot does, so the affined block is the same block with every shot affined: the body, and each `rest`.
Each shot then completes on the start scheduler, so the next one is started there, and the block completes there.
A shot known to complete where it started, such as `just(x) | then(f)`, is not rescheduled.
A coroutine `ex::task` passes whatever it awaits through `ex::affine`, so a block awaited in a task is affined shot by shot without being asked.

In `beman::execution`, `just`, `just_error`, `just_stopped` and `read_env` are known to complete where they start.
`then`, `upon_error`, `upon_stopped`, `write_env`, `into_variant`, `stopped_as_error`, `stopped_as_optional`, `bulk` and `when_all` pass the question on to their children.
Anything else, `let_value` included, is rescheduled.

An escape is not marked that way, on purpose.
Under `affine` every re-entry goes through the scheduler, so a loop of escapes runs at one stack depth unless that scheduler is `inline_scheduler`.
The scheduler comes from the environment and the hop is a `continues_on`, so nothing here is hidden from the sender model.

## In a coroutine

A Haskell `callCC` block is usually written in do-notation:

```haskell
safeDouble n = callCC $ \k -> do
    when (n < 0) (k (-1))
    return (n * 2)
```

A coroutine `ex::task` is how a do-block over senders is written in C++, with each `co_await` a bind.
An escape is a sender, so it can be awaited:

```cpp
ex::task<int> safe_double_body(smd::escape_fn<int> k, int n) {
    co_await k.when(n < 0, -1);
    co_return n * 2;
}

auto safe_double = smd::call_cc<int>([n](auto k) { return safe_double_body(k, n); });
```

When an awaited escape is taken, the coroutine is abandoned at that `co_await`.
The task completes stopped, its frame is destroyed, and the block delivers the escaped value.
A coroutine can also be the `rest` of the two-argument form, and re-entering it runs a new coroutine in the place of the one that jumped.
Each pass allocates a coroutine frame, where a `rest` built from sender adaptors allocates nothing.

A block can be awaited from a task as well.
The task affines it, so the coroutine resumes on its own scheduler whichever thread the escape was taken on.

## Limits

- **`escape` belongs to its block.**
  It points into the block's operation state and must not outlive it.
  Starting an escape after the block has completed is a hardened precondition violation: a contract assertion where the compiler has C++26 contracts, and a call to `std::terminate` elsewhere.
  gcc 16 in C++26 mode compiles the contract assertion whether or not `-fcontracts` is given, and links the default violation handler only with it.
  Pass `-fcontracts`, or define `SMD_CALLCC_NO_CONTRACTS` to get the `std::terminate` form.
  `make TOOLCHAIN=gcc-16-contracts` builds and tests the contract form.
  With the one-argument form the block has completed when its body has, so that form cannot re-enter.
- **One escape per shot.**
  The first escape started while a body or a `rest` is running wins, and later ones are ignored.
- **One continuation at a time.**
  The two-argument form re-enters the continuation.
  It does not run it from two places at once: `when_all(escape(1), escape(2))` is one escape and one ignored, and never two runs of `rest`.
- **The escape lives on the stopped channel.**
  An escape sender completes `set_stopped()` and its value is delivered afterwards.
  Code that handles stopped, such as `ex::upon_stopped`, therefore runs while the abandoned work unwinds, as a `finally` would.
  It cannot change where the escape goes or what it carries.
  In Haskell `escape v` has every result type, so it fits either arm of a conditional.
  Here a bare `escape(v)` has no value completion at all, so it is not a valid `when_all` child (beman's `when_all` requires each child to have exactly one value completion) and cannot be one of two `let_value` return types.
  Use `escape.when(cond, v)` for a conditional.
  As a `when_all` child, use `escape.value(v)`: it advertises `set_value_t(ValueType)` and completes its own receiver with `v` while still triggering the escape (see `callcc_when_all.cpp`).
  The work after an `escape.value(v)` therefore carries on until it observes the stop request, where the work after `escape(v)` is abandoned at once.
  That makes `escape.value(v)` a convenience with no Haskell counterpart: `k x` never returns to the code that called it.
  It also needs the value twice, once for the block and once for its own receiver, so `ValueType` has to be copyable to use it.
  `escape(v)`, `escape.when(cond, v)` and the two-argument form only move the value.
- **Synchronous shots nest on the stack.**
  The next shot is started from inside the completion of the one it replaces, and all of the block's state is in its operation state.
  A `rest` that completes inside its own `start()` therefore starts its successor further down the same stack.
  A long loop of those needs a scheduler, so that each shot completes from it: `ex::affine` on the block, or a hop written in `rest`.
- **A stop request ends re-entry.**
  Once the outer receiver's stop token has been triggered, an escape in the two-argument form completes the block with `set_stopped` and does not start `rest` again.
  An error or a stopped completion from `body` also bypasses `rest`, as with `let_value`.
- **`ValueType` is explicit** (`call_cc<int>(...)`): the escape factory's
  signature must be known before `f` runs — the factory type depends on
  `ValueType`, and `f` receives the factory, so the type cannot be deduced from
  how `f` uses the factory. Two convenience forms reduce the ergonomic burden:
  - `call_cc_void(f)` — for early exit with no return value (`monostate`).
  - `call_cc_from(f)` — deduces `ValueType` from a typed parameter:
    `call_cc_from([](smd::escape_fn<int> escape) { ... })`. Only works for
    non-generic lambdas.

  Both wrap the one-argument form.
  The two-argument form has no such variants, and the escape that `call_cc_void` hands out has no `when`.
- **Cancellation is cooperative.** Abandoned work is asked to stop via stop
  tokens; inner work that ignores its stop token is not forcibly interrupted —
  the block waits for it to finish. This matches P2300's design philosophy:
  `when_all`'s internal cancellation has the same property.
- **Value type consistency.** The escaped value type and the inner sender's
  normal value completion must be consistent for single-value consumers (e.g.
  `sync_wait`) to accept the block. Ensure both paths produce the same type,
  or use different completion channels (see `callcc_exception.cpp`, where the
  escape fires from `let_error` and the normal path flows through `set_value`).
- **gcc 15 or later.**
  gcc 14 stops with an internal compiler error in the vendored `beman.execution`, in its `transform_sender.hpp`.
  CI builds with gcc 15, clang 19 to 22, Apple clang and MSVC.

## Examples

Seven runnable demonstrations live in [`src/examples/`](./src/examples). Build
them with `make TOOLCHAIN=gcc-16` (or your toolchain of choice) and run the
binaries from the build tree.

- **`callcc_early_return.cpp` — early return.** Reaches the escape half-way
  through a pipeline and jumps straight out; the trailing stages never run. A
  second graph that does not take the escape runs to completion, for contrast.
- **`callcc_exception.cpp` — exception-like non-local exit.**
  The escape is taken conditionally, shown two ways.
  `raise.when(n < 0, -1)` is the Haskell `when`.
  In the second version a stage throws on bad input, and an `ex::let_error` handler is the `catch` and escapes with a recovery value.
- **`callcc_deep_escape.cpp` — escape from deep nesting.** Escapes from the
  innermost of three nested `let_value` levels straight back to the boundary,
  bypassing both outer trailing stages (verified with side-effect flags).
- **`callcc_reentry.cpp` — re-entering the continuation.**
  A counting loop written as a jump back into the continuation, and a retry whose failure handler jumps back with the next attempt number.
  Both use `call_cc<int>(body, rest)`.
- **`callcc_coroutine.cpp` — the do-block.**
  The body and the `rest` written as coroutines that `co_await` the escape, and a block awaited from inside a task.
- **`callcc_when_all.cpp` — value-channel escape in `when_all`.** Uses
  `escape.value(v)` as a `when_all` child, demonstrating the value-channel
  escape that satisfies `when_all`'s completion-signature constraint.
- **`callcc_void_escape.cpp` — void escape with `call_cc_void`.** Early exit
  carrying no value (`std::monostate`), using the `call_cc_void` convenience.

## Project scaffolding

The repository also serves as a working C++ project scaffold: CI, linting,
packaging, docs, presentation export. It is generated from my
[steve-downey/example](https://github.com/steve-downey/example) Copier template,
so much of what follows is boilerplate shared with every project I start that
way — `.copier-answers.yml` records the answers, and `copier update` pulls in
later template changes.

The C++ src is all in the ./src directory, including the headers and tests. Take a look at [The Pitchfork Layout Spec](https://www.w3.org/publications/spec-generator/?type=bikeshed-spec&output=html&die-on=fatal&md-date=&url=https%3A%2F%2Fraw.githubusercontent.com%2Fvector-of-bool%2Fpitchfork%2Fdevelop%2Fdata%2Fspec.bs&file=) for some discussion about merged layouts. Short answer is that include directories are an install location, not a source location, but that the directory layouts must still be coherent. Tests are co-located because tests are important and the further away they are, the more they will be dropped.

The CMake is contemporary, post-modern, so not just target oriented, it is also file set oriented.

GitHub Actions are set up to make sure everything I expect to work actually does.

There is a top-level Makefile to drive workflow. Its default is to build and run all tests for the project.

The project leverages `uv` and PyPI to install the tools that it requires. It installs them into a local virtual environment so as not to make system wide changes.

The [pre-commit](https://github.com/pre-commit/pre-commit) framework is used to drive linters both locally and in GitHub Actions. Clang format is enforced, as is a CMake format. I've given up doing this by hand. Yaml is even worse. Spellcheck, for code, also.

The infra directory is vendored in from the [Beman Project](https://github.com/bemanproject/infra) supporting [infra](https://github.com/bemanproject/infra) project. Right now for install of the project. Many of the GitHub actions in .github/workflows/ also use Beman scripts and tools. The CMakePresets.json exists largely to support those tools. I find the workflow [Makefile](./Makefile) easier to extend with less combinatorial explosion.

Compilers are expected to be available on PATH with versioned names, such as `g++-15` or `clang++-21`. Toolchains are in the ./etc/ directory.

`make` by itself uses the system `c++` compiler. For others, e.g., `make TOOLCHAIN=gcc-15` will use the etc/gcc-15-toolchain.cmake toolchain, which sets CXX to be gcc-15. By default the build and test is address sanitized, plus some compatible sanitizers. Alternatives are specified with CONFIG, e.g. `make TOOLCHAIN=gcc-15 CONFIG=RelWithDebInfo`.


## Presentations with Emacs and org-transclusion

`make presentation` builds and tests the project, then runs [nobiot's org-transclusion](https://github.com/nobiot/org-transclusion) and org-export over the `.org` files to produce HTML for use in presentations. The point of transcluding the real source is that the code in a talk is the code that actually compiled and passed its tests, rather than a snippet that has since drifted.

## The workflow Makefile

The Makefile provides a variety of tools. It installs most of them from PyPI, as long as `uv` is available, into a local `.venv` so as not to mess up the rest of your environment.

```shell
(callcc) sdowney@pwyll:~/src/callcc/callcc (main ±)
$ make help
clean                          Clean the build artifacts
clean-venv                     Delete python virtual env
compile                        Compile the project
compile_commands.json          symlink the current compile commands db
compile-headers                Compile the headers
coverage                       Build and run the tests with the GCOV profile and process the results
ctest                          Run CTest on current build
dev-shell                      Shell with the venv activated
docs                           Build the docs with Doxygen
help                           Show this help.
install                        Install the project
install-uv                     install uv via `pipx install uv`
lint                           Run all configured tools in pre-commit
lint-manual                    Run all manual tools in pre-commit
mrdocs                         Build the docs with MrDocs
realclean                      Delete the build directory
show-venv                      Debugging target - show venv details
test                           Rebuild and run tests
testinstall                    Test the installed package
venv                           Create python virtual env
view-coverage                  View the coverage report
```

`lint` uses pre-commit to drive the various lint tools.

The code in infra is Apache 2.0 licensed, see https://github.com/bemanproject/infra for more details. The CMakeLists.txt is derived from https://github.com/bemanproject/exemplar the purpose of which is to be a concrete but boring example of a well behaved CMake C++ project using the current tools and practices.

The css in `etc/`  is exported from emacs based on the modus tinted themes via `org-html-htmlize-generate-css` .

The Makefile that drives the workflow is mine, is Apache 2.0 licensed, and take what you need from it. No part of it is interesting enough to be protected.
