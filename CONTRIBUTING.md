# Contributing to flowingside

Thanks for helping improve flowingside. This guide covers the shortest reliable path from an issue to a reviewed change.

## Before you start

- Search existing issues and pull requests before opening a duplicate.
- For a significant feature or behavior change, open an issue first so maintainers can agree on scope and compatibility.
- Keep pull requests focused. One change or tightly related set of changes should be easy to review.

## Development setup

Install the system dependencies listed in `README.md`, then build and test:

```bash
python3 build.py --release --test -j4
python3 tests/test_e2e.py
python3 build.py --bench
```

Use the smallest test that proves the change, but run the unit and end-to-end suites before requesting a review.

## Pull requests

1. Create a branch from `main`.
2. Add or update tests for behavior changes.
3. Update `README.md`, `CHANGELOG.md`, CLI help, or package metadata when user-visible behavior changes.
4. Use focused commit messages and include relevant issue numbers.
5. Complete the pull request template and verify the CI checks.

## Reporting bugs

Use the bug report issue form and include:

- Flowingside version (`flowingside --version`)
- Operating system and architecture
- Exact command or configuration
- Expected and actual behavior
- Relevant logs with credentials, tokens, and private paths removed

## Security issues

Do not open public issues for suspected vulnerabilities. Follow [SECURITY.md](SECURITY.md).
