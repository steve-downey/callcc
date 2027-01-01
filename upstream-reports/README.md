# Reports for upstream

Drafts of issues for [`beman.execution`](https://github.com/bemanproject/execution), each with the program that reproduces it.
They were found while building `call_cc` on the vendored copy, at upstream commit `52335a9e`.
None has been filed.

- [`gcc-14-transform-sender.md`](gcc-14-transform-sender.md): gcc 14 stops with an internal compiler error on including the header.
  This is why this repository no longer builds with gcc 14.
- [`affine-invalid-start-scheduler.md`](affine-invalid-start-scheduler.md): `sender | affine` compiles and does not reschedule when the start scheduler is not a `scheduler`.

The programs are not part of the build.
Compile one against an upstream checkout with `-I include`, as its report shows.
