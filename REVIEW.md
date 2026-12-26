# REVIEW.md

Note: review the code in a subagent before merging.

## Task for the review subagent

Review the changes on the current branch against `master`
(`git diff master...HEAD`), plus any touched test files.

## Scope sizing

- First take stock of which files the change touches and how large it is,
  then size the review to that list.
- A small change gets a few focused reviewers plus one verify vote,
  not the full multi-angle shape.
- Scale the number and diversity of reviewers to the request,
  then stop on evidence state or an explicit caller or runtime boundary.
- A fixed batch count never proves completion.
- Stopping below the sized minimum on a caller or runtime boundary
  is partial coverage; the verdict cap in Report format applies.

## Rules (same as the original review protocol)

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
- Adversarial verification: give the skeptic a concrete falsification target
  for each material claim; retain only claims that survive inspected
  counterevidence, and mark an unavailable or invalid verdict unresolved.
- For behavior, abuse resistance, and a reported failure, use separate
  correctness, security, and reproduction lenses,
  each with a distinct falsification target.
- Challenge the diagnosis, not just the patch: for a reported failure,
  state each alternative mechanism consistent with the symptoms and
  rule it in or out from inspected code. Untested trust is unresolved.
- Trace changed values to every reader: when a change alters the value
  or domain produced at a site, list every read of that value and
  check each one, not just the readers the description names.
- Fix the class, not the instance: when a change mirrors a precedent
  or handles one member of a kind, list the kind's members and
  disposition each (covered, out of scope with reason, or unresolved).

## Patterns to watch for (from past review rounds)

- Validate wire lengths before pointer arithmetic. Count the full header
  against capacity and distinguish missing bytes from a frame that cannot fit.
- Cached hardware state dies with its fd: closing or reopening a device
  invalidates state cached from it (LNB voltage/tone, DiSEqC position).
  Audit every cache (e.g. `old_pol`/`old_hiband`/`old_diseqc`) on each
  close, reopen, and device-switch path.
- Newly load-bearing fields must join change detection: when a field
  starts selecting hardware or state (delivery system picking a
  frontend), every compare/retune/dedup function must compare it,
  or same-parameter changes silently never take effect.
- Probing must reach the state that routes: filling per-device
  capability (frontend systems) without merging it into selection
  state (adapter systems) leaves failure-retry paths unreachable.
- Dead states need a reachable recovery: a failure that leaves a
  resource unusable (closed fd, cleared active index) must have a
  close/reinit path, and an identical retry must not report success
  while the resource is still dead.
- State set before success must reset on failure: fields assigned
  before an operation completes (active frontend set before open)
  need a reset on every failure and close path, not just the happy one.
- Apply downloaded configuration only after validating the complete response.
  Check that timeouts and interrupted transfers preserve the last good state.
- Check driver semantics before designing fd lifetime: shared
  hardware constraints live in the driver source (single demod
  behind two frontends, `mfe_shared` EBUSY on second write-open);
  read it before assuming opens, switches, or closes are cheap.
- Settle provisional routing against its authoritative table: a
  cache-based route taken before the table arrives (PAT) must be
  rechecked once the table is authoritative, and absence must retire
  cached stamps only after every section of the version arrived.
- Keep dispatch filters open until the assembly completes: a
  version-matching (REVERSE) filter narrowed after the first section
  starves the remaining sections, and table membership must be
  tracked by advertised identity so members parsed between
  sections still resolve at completion.

## Convergence

- Open discovery and a known evidence gap are different jobs.
- Open discovery: track seen items across rounds; a round with no fresh item
  is dry; stop discovery after two consecutive dry rounds.
  A caller limit, capacity boundary, or runtime budget may stop it earlier;
  that stop is partial unless all requested scope is covered.
- Explicit gap follow-up: dispatch exactly one focused follow-up per gap
  lineage, then carry the narrowed, reworded, or still-unresolved descendant
  unchanged into synthesis. Never re-dispatch its new wording as a new gap.

## Checklist

- Correctness: logic errors, edge cases, off-by-one, error handling.
- Security: injection, unsafe input, secrets.
- Concurrency: races, deadlocks, lifetime issues.
- Style: comments max 2 lines (see AGENTS.md); match surrounding conventions.
- Tests: changed behavior covered, each pinning both the new outcome
  and the preserved outcome; no weakened assertions or skipped tests.

## Report format (adapted for agent reporting)

- Findings ordered by severity: blocker / major / minor.
- Each finding: `path:line`, short description (1-2 lines), suggested fix.
- End with a one-line verdict: approve / approve with comments / request changes.
- Cap the verdict to the coverage: a bare approve needs every rule
  above applied to each material surface; bounded coverage names its
  gaps as residual risk, verdicting at most approve with comments.
- State omitted scope for top-N, sampling, no-retry, capacity, caller limit,
  and runtime budget boundaries; never describe a bounded sample as exhaustive.
