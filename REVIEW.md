# REVIEW.md

Review the code in a subagent before merging.

## Task for the review subagent

Review only issues introduced by the diff, including changes to tests.
Use the PR's target branch (normally `master`) and the exact head under
review. Record both the merge base and head commit IDs. For a local
review against `master`, use `git diff master...HEAD`.

## Establish what the diff caused

- For each candidate finding, identify the changed line, the affected
  caller or input, and the consequence. Read unchanged code as needed
  to establish that link, even when the symptom appears outside the diff.
- Compare the same scenario on the merge base and the head. Use the same
  inputs, settings and test environment. If a run is impractical, trace
  both paths and identify the exact change that causes the difference.
- Report only failures the diff introduces or makes worse. Omit
  pre-existing issues from findings, severity counts and the verdict,
  even when a new test exposes them or the diff touches the same line.
- If a new caller reaches a faulty helper, show how the diff makes
  that path reachable and limit the finding to the new impact.
- If attribution is uncertain, record the missing evidence as a coverage
  gap. A failing test on the head alone does not establish causation.
- On re-review, check the current head against its merge base. Use the
  previous head to verify fixes and refresh the comparison after a rebase.
- For stacked PRs, check `git log base --not HEAD` for drift from the
  base and review the interaction with missing commits before
  approving the top commit.

In PR #1614, `-d 0:1-0 -k` worked on base `ce3e06f` and failed on
head `31f8ea2` because the adapter copied the default before `-k`
was parsed. Report that regression. Both revisions lost `~` when XML
discovery went from one tuner to zero and back to three. Omit that
existing failure.

## Required C++23 style

Use C++23 constructs in new and rewritten production code and tests.
Report violations of the rules below, including new uses of C constructs
where a C++ alternative serves the same purpose. CMake requires C++23
for every build. The `CXX23` option controls stack traces.

- Use `nullptr`, value initialization (`T{}`), named casts and typed
  `constexpr` constants. Use `enum class` for new groups of related
  values and `std::to_underlying` when an interface needs the integer.
- Use RAII for ownership and locks. Use standard containers and smart
  pointers for owned data, `std::span` for borrowed buffers and
  `std::string_view` for borrowed text. Check the lifetime of each view.
- Use range-based loops and standard algorithms for traversal and
  searches. For a substring check, use `text.contains(key)`. Use
  `std::ranges::find` when the position matters.
- Keep C interfaces at the API boundary. Convert to the required
  representation at the call site and keep the surrounding code in
  C++23. Check support on the project's target toolchains.

## Scope sizing

- Size the review to the changed files and the paths they affect.
- For a small change, use a few focused reviewers and one independent
  verifier.
- Scale the number and diversity of reviewers to the request,
  then stop on evidence state or an explicit caller or runtime boundary.
- Batch remaining review angles into one run when runs are token-heavy;
  do builds and tests directly instead of one run per angle.
- A fixed batch count never proves completion.
- Stopping below the sized minimum on a caller or runtime boundary
  is partial coverage. Apply the verdict limit in Report format.

## Review rules

- Discovery pointers are not inspected evidence when the body is readable.
  Open and read every implementation and test body you cite.
  Search and grep output only locates candidates.
- Back every assigned claim with inspected evidence, or name it as unresolved.
- Track `complete` (boolean), `evidence` (list), and `unresolved` (list).
  Treat an unsuccessful result, missing or wrong-typed data,
  `complete !== true`, or nonempty `unresolved` as incomplete.
- Never use data from an unsuccessful result as evidence or gap disposition.
- Critic unavailability is a synthesis note, never a research gap.
- Preserve compact evidence, provenance refs, and every unresolved item
  in synthesis. Synthesize from compact structured results,
  not from uninspected summaries. Disclose omitted scope.
- Use independent verification when a claim has materially different
  failure modes. Repeating the same prompt is not independent coverage.
- Split reviewers across genuinely different evidence surfaces
  (implementation, tests, design records, operational traces).
  Different role names do not increase coverage with the same search plan.
- Give the verifier a concrete way to disprove each material claim.
  Retain only claims that survive counterevidence. Mark unavailable
  or invalid verdicts unresolved.
- Verify each Major finding against the code before posting: check what
  the cited flag actually gates before claiming a permanent effect.
- When model output is clipped, reconstruct the lead finding from the
  cited code (getters, callers, init paths) rather than re-running;
  verify the claimed path is reachable.
- For behavior, abuse resistance, and a reported failure, use separate
  correctness, security, and reproduction lenses,
  each with a distinct falsification target.
- For a reported failure, consider alternative explanations for the
  symptoms and check each against the code. Mark unverified assumptions
  unresolved.
- When a change alters a value or its range, trace it to every reader,
  including callers outside the changed files.
- When a change handles one member of a group, check other members
  affected by the same change. Record coverage and unresolved cases.

## Patterns to watch for (from past review rounds)

Use these patterns to test the diff. Each finding still needs evidence
that the change introduced the problem.

### Input and protocol state

- Join sparse status records and previous samples by slot ID. Test slots
  appearing and disappearing between polls.
- Expand tokens once over the original template. Test replacement text
  that contains another token.
- Validate wire lengths before pointer arithmetic. Count the full header
  against capacity and distinguish missing bytes from a frame that cannot fit.
- Bound nested descriptor loops by their enclosing section, excluding
  the CRC. Reject incomplete data before publishing a cache entry.
- Process every PSI section in a packet, including a section that ends
  before the pointer target. Check each section's filter match and CRC.
- Apply only current table versions. Wait for all sections of one
  version before retiring services or replacing PID mappings.
- Apply downloaded configuration only after validating the complete response.
  Check that timeouts and interrupted transfers preserve the last good state.
- Distinguish a missing value from a valid zero, such as TSID 0.
  Test the first observation as well as a repeated value.
- Keep errors local to each request. Preserve the primary failure
  through cleanup and distinguish permanent errors from retryable ones.

### Configuration and hardware

- Invalidate cached hardware state on close, reopen and device switch.
  Check `old_pol`, `old_hiband` and `old_diseqc` for LNB and DiSEqC state.
- Include every field that selects hardware or state in comparison,
  retuning and deduplication. Test a delivery system change at the
  same frequency.
- Make probed frontend capabilities available to adapter selection.
  Check that the router can reach a fallback after a failed probe.
- Check the driver before changing descriptor lifetimes. Two frontends
  can share one demodulator. With `mfe_shared`, a second write-open
  can return `EBUSY`.
- Keep server policy independent of its current devices. Test discovery
  when the device count drops to zero and later recovers.
- When copying defaults into devices, check both option orders. An earlier
  option can allocate a device before a later option sets its default.
- Replacing a preset must clear stale entries from the previous one.
  Test repeated options with a shorter second list.
- Key caches on the settings actually applied. Normalize defaults the
  same way in tuning, comparison and lookup. Test cold and warm tunes.
- Config-derived flags must survive rediscovery re-add (an XML path
  re-adding servers with a flag hard-coded off loses the setting);
  display changes need discriminating tests too.
- Snapshot-at-alloc is behavior-preserving only when the snapshotted
  opts are written once at startup parse; verify all readers switched
  (zero remnants of the old flag) before approving.
- Rebut automated findings against the code before accepting. Open-time
  gap-fill that never merges into the dispatch state leaves it
  understated after a boot-time `EBUSY`.

### Recovery and subscriptions

- A closed descriptor or cleared active index needs a recovery path.
  Retry the same request and verify the resource works before reporting
  success.
- Reset provisional state on every failure and close path. Check fields
  assigned before success, such as the active frontend before open.
- When a table changes, reconcile derived subscriptions even for running
  services. Test PID replacement with no other changes and preserve
  explicit requests and shared PIDs.
- Reconcile deferred-validity flags when cleared: filters installed
  while stale are never reclassified when install is sync and parsing
  is async, so check install-vs-clear ordering for state-gated routing.
- Check the result of a retry after freeing slots. A full table can
  still leave a batch incomplete even when some entries were added.
- Check every step of a PID migration, including removal and restoration
  of siblings. Test the primary PID first and ensure retries run without
  another client request.
- Preserve updates that arrive during a running pass. Retry on the
  owning adapter and recheck ownership before applying deferred work.
- Record a send for deduplication only after success. On reconnect,
  replay active registrations and leave failed or unsent items retryable.

### Ownership and concurrency

- Check capacity before indexing or reserving a slot. Exercise the
  last valid index, a full pool and concurrent allocation.
- Trace descriptor ownership through partial setup and registration
  failure. Close unregistered descriptors and release reserved slots.
- Check lock order across callbacks and cleanup. After dropping a lock,
  revalidate the object and its identity before acting on a reused ID.
- Read shared state under the writer's synchronization, including in
  logging and status paths. Snapshot related fields together.
- Drain atomic counters with exchange so concurrent increments survive
  sampling. A separate read and reset can lose increments.
- When a change adds locking around shared state, check every reader
  of that state for unlocked reads of the same class. Snapshot
  discipline is hygiene, not safety, where a bounds check already
  makes stale reads memory-safe.
- When a patch adds a fifo/counter pair, verify the destructor path
  decrements the new counter; audit sibling readers of the same class
  for unlocked access.
- Check the lifetime of borrowed data and pooled objects across reuse.
  Value-initialize temporaries with owning destructors. Restore test
  globals before stack objects go out of scope.
- Check liveness before exporting pooled records. Test the interval
  between closing a slot and reusing it.

### Build dependencies

- Keep shared third-party headers on a dedicated include path. Check that
  cross-compilers cannot search the build host's system headers.

## Convergence

- Open discovery and a known evidence gap are different jobs.
- Track diff-related items across discovery rounds. Stop after two
  consecutive rounds with no new items.
  If a caller limit, capacity boundary or runtime budget ends discovery
  earlier, report partial coverage unless the requested scope is complete.
- Assign one focused follow-up per evidence gap. Carry any remaining
  uncertainty into the report, even if the follow-up narrowed the gap.

## Checklist

- Check logic, boundaries, error handling, input validation and secrets.
- Check for races, deadlocks and lifetime issues.
- Enforce the C++23 rules above and the two-line comment limit in AGENTS.md.
- Verify tests cover both changed and preserved behavior. Check for
  weakened assertions and skipped tests.
- Discriminate each new regression test before approving: a test that
  passes with and without the fix guards nothing (verified by a
  reverse-apply probe).
- When an option moves from global opts onto the device, drop the dead
  resets in tests the diff already touches.

## Report format (adapted for agent reporting)

- Order findings by severity from blocker to major to minor.
- For each finding, give the changed `path:line`, triggering scenario,
  base and head behavior, evidence linking the difference to the diff,
  and a suggested fix.
- End with a one-line verdict using `approve`, `approve with comments`
  or `request changes`.
- Use `approve` only with complete coverage. With limited coverage, list
  the gaps and give at most `approve with comments`.
- State what was omitted due to sampling, skipped retries, capacity,
  caller limits or runtime budgets. Identify the scope of every sample.
