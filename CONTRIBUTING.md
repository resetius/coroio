*Thank you for your interest in contributing to coroio!*

When in doubt about how to implement something or how it fits into the project, please open an issue for discussion first.

# Pull requests

* File PRs against `master`.
* One fix or one feature per PR. Do not stack PRs on top of each other: open the next one after the previous one is merged.
* PRs are squash-merged, so the PR title becomes the commit title on `master`. Keep it to one line that says what the change does.
* Every fix comes with a test in `tests/` that fails without it. One small test per bug is usually enough.
* CI must pass on Linux, macOS and Windows. Tests use GoogleTest and are built with `-DCOROIO_BUILD_TESTS=ON`.
* Keep the diff small: do not reformat or refactor code that the change does not need.
* Do not duplicate logic. If the same check is needed in two places, move it into a helper.

# Code style

Follow the style of the surrounding code:

* Types start with `T`, interfaces with `I`; local variables are `camelCase` without underscores.
* Comments are in English and short: they say why, not what.

# AI-assisted contributions

Using AI assistants for contributions is fine if you take responsibility for the code in question, i.e. you understand it fully, have reviewed it, and are willing to work with maintainers to address any feedback in your pull request.
Please do **not** include AI tools in your commit history: no `Co-Authored-By` trailers or "Generated with" lines for them in commits or PR descriptions. Every commit should be wholly owned by humans.

Furthermore, by contributing AI-assisted or AI-generated code to this repository, you additionally assert that you have exercised sufficient review, judgement and creative direction over such tools such that the resulting material can reasonably be considered your original creation. You are not aware of any third-party license, intellectual property claim or other restriction arising from any AI usage that is associated with any part of your contribution.

# License

By contributing, you agree that your contribution is licensed under the [BSD 2-Clause License](LICENSE) of the project.
