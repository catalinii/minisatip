# AGENTS.md

Instructions for all AI coding agents working in this repository.

- Keep code comments succinct: maximum 2 lines per comment.
- Prefer one line; use the second line only when needed for clarity.
- Never expand a comment beyond 2 lines; shorten or split the code instead.
- Use C++23 constructs in all new and rewritten C++ code, including tests.
  Use C interfaces only where an API requires them. See REVIEW.md for examples.
- Review only issues introduced by the diff. Follow the scope and evidence
  rules in REVIEW.md.
- Patterns live in REVIEW.md ("Patterns to watch for"), not here.
  When a review or bug-fix round surfaces a reusable failure pattern
  that REVIEW.md does not cover yet, add it there as a concise bullet;
  check the existing rules and checklist first to avoid duplicates.
