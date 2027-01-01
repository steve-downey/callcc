# gcc 14 ICE in `transform_sender.hpp` since "Propagate noexcept through transform_sender and connect" (#356)

Including `<beman/execution/execution.hpp>` crashes gcc 14.

```cpp
#include <beman/execution/execution.hpp>
int main() {}
```

```
$ g++-14 -std=c++23 -fsyntax-only -I include gcc-14-transform-sender.cpp
include/beman/execution/detail/transform_sender.hpp:41:43: internal compiler error: in add_outermost_template_args, at cp/pt.cc:648
```

The compiler is `g++-14 (Ubuntu 14.3.0-14ubuntu1.1) 14.3.0`.
The instantiation that dies is `transform_sndr_recurse<indeterminate_domain<>, set_value_t>`, reached from `is_nothrow_trans_sndr<detail::token_test_sender, detail::token_test_env>`.
Line 41 is the `requires`-expression used as the condition of the `conditional_t` in the `domain_t` alias template.

`git bisect` with that two-line program gives:

- last good: `a3f8a06d`, "Fix lifetime of held objects (#355)", 2026-11-24
- first bad: `db6fb4b3`, "Propagate noexcept through transform_sender and connect (#356)", 2026-11-26

It still fails at `52335a9e`.
gcc 15 and clang 19 to 22 compile the same revision.

I know gcc 14 is no longer in the CI matrix here.
If it is out of support, a line saying so in the README would have saved me the bisect.
If it is meant to work, the `requires`-expression inside the alias template is where the compiler stops.
