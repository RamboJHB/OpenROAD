# Filler overlay repair specification

## Scope

Filler repair (FR) evaluates the final layout of one standard-cell operation.
It fills sites released by that operation and can swap nearby filler masters
to satisfy implant checks. The checker and FR leave UDM, Grid, Network, Nodes
and filler settings unchanged. See the [handoff](../src/dpl2/HandOff.md) for
porting steps, build commands and recorded test results.

| Operation | Request | Standard-cell record in the final batch |
| --- | --- | --- |
| Resize or move via `isLegal` or `findLeg(LeafCellID, ...)` | Temporary target, old std Delete and any intersecting filler Deletes | One `Replace` preserving the original instance ID |
| Insert via `findLeg(PinID, ...)` | Temporary target and one or more intersecting filler Deletes | One named `Add` whose UDM instance the caller creates first |
| Remove and refill | Null target and exactly one std Delete | The caller's std `Delete` |

For insertion and replacement, every target site must belong to a selected old
footprint. Only the old standard cell can be disjoint from the target. FR never
expands the set of deleted instances on its own.

The supported target and filler footprints span one or two rows.
Orientations `R0`, `R180`, `MX` and `MY` depend on the site stack, master
symmetry and checker constraints. Fixed and otherwise noneditable fillers
remain present for DRC. A candidate cannot delete, replace or overlap them.

Placement search derives orientation from the destination site. Search and
commit check the whole stack. For an explicit pattern, each child site's name,
height and composed orientation must match its row. A vertical mirror reverses
the sequence. Without an explicit pattern the named site repeats as needed.
A matching tall parent site can span multiple Grid rows. The adapter accepts
ordered site/orientation pairs and rejects unknown encodings.

## Request and result

The repair-capable checker builds a `CheckRequest` from the target and overlay.

```cpp
struct CheckRequest {
  const Node* cell = nullptr;
  GridX x{0};
  GridY y{0};
  PhysOrientation orientation = PhysOrientationE::R0;
  std::vector<CellChangeRecord> overlayChanges;
};
```

For a non-null target, `cell` supplies identity and master. The checker takes
placement from `x`, `y` and `orientation` even when the temporary Node stores
different values. A null target requests standalone removal and full refill.
The old instances must still be resolvable in the live placement during a probe.

Only `Delete` records with distinct committed `LeafCellID` values are valid
in `overlayChanges`. The checker validates the target, registered masters,
any supplied original master, Grid ownership and coverage site by site.
A larger total deleted area cannot compensate for an uncovered target site.

```cpp
explicit FillerRepairEngine(const ipl::ImplantLayerChecker& checker);
bool isReady() const;
RepairOutcome repair(const ipl::CheckRequest& request) const;
```

### Record ownership

| Boundary | Records |
| --- | --- |
| `CheckRequest::overlayChanges` | Real old std and filler Deletes supplied by the caller |
| `checkPlaceWithOverlays` candidate | Only proposed filler Adds and Replaces. The original request already carries the Deletes. |
| `RepairOutcome::changes` and successful checker output | Real filler Deletes exactly once, final filler Adds and effective filler Replaces |
| `DePlace::isLegal` and `findLeg` output | The full filler result and the target std operation, ready for one commit after any required std UDM creation |

For example, growing a two-site std cell into the first site of an adjacent
two-site filler produces one filler Delete and one one-site Add. DePlace
appends one std Replace. Replaying the input Deletes would duplicate the
filler Delete and incorrectly remove the std cell.

A filler Replace keeps the original instance, footprint and orientation.
A new filler that changes master during search still produces just one Add
with its final master. FR filters no-op Replaces. On failure `hasSolution`
is false and the engine returns no partial records. A failed probe leaves
the caller's existing output unchanged.

### Filler names and serial lifetime

The configured prefix precedes this stem. A nonempty prefix gets a separating
underscore unless it already ends in one. The default is `ECOFILLER` and an
empty or absent prefix leaves the stem unchanged.

`FILLER_REPAIR_<row>_<col>_W<widthDBU>_H<rows>_<index>_C<anchorId>_F<serial>`

In `ECOFILLER_FILLER_REPAIR_6_814_W342_H1_2_C12524_F17`, the tile starts
at Grid row 6, column 814, spans 342 DBU and one row, and is the third Add
in this tiling. `12524` is the anchor's Network Node ID. `17` is the serial.
Neither number is the new filler's UDM ID. The anchor is the old std Node
when present. Otherwise FR uses a requested Node in the Delete set, then an
overlay covering the target origin, then the smallest overlay Node ID.

- Each `FillerRepairEngine` owns one `std::atomic<std::uint64_t>` shared by
  concurrent probes. `nextFillerSerial()` reserves a serial before checking
  each candidate Add. All master alternatives for that Add retain its name.
- The first serial is `1`. The last is `18,446,744,073,709,551,615`
  (`2^64 - 1`). A guarded compare-and-exchange prevents wraparound. An attempt
  to allocate another Add returns no solution and emits `FillerSerialExhausted`
  when FR tracing is enabled. Swap-only repairs need no serial.
- Discarded probes consume serials. Commit, deletion and moving a filler
  never recycle them. Repeated probes can produce identical placement with
  different names. Thread scheduling determines which probe gets each serial.
- The guarantee covers distinct Adds generated by **one live engine**.
  FR does not scan UDM for names or persist the counter. A rebuilt engine
  starts again at 1, including after a design reload. Other engines, existing
  instances, caller-generated names and replaying the same record fall outside
  this guarantee. See [commit checks](#commit-checks).

## Repair behavior

Let `D` be all sites owned by the old standard cell and selected deleted fillers,
and `T` the target sites (empty for standalone removal). Require `T` to be
a subset of `D`.

- Exact cover (`D == T`) uses the existing surrounding-filler swap search.
  Direct DRC success still returns any required real filler Deletes.
- Non-exact cover (`D != T`) exactly tiles `D - T` using configured,
  site-aligned one- or two-row filler masters. Added fillers use legal site
  orientations and cannot overlap the target or unchanged instances. Released
  sites require filling even when direct target DRC is legal.
- A tiling may pass directly or require changing its new fillers' masters and
  swapping surrounding fillers. Master alternatives preserve each footprint.
  FR validates candidate layouts with `ImplantLayerChecker::checkPlaceWithOverlays`.

Each resize or move candidate uses the final target, old std Delete and all
intersecting filler Deletes in one request. FR only needs to tile `D - T`.
An old cell that cannot be refilled after standalone removal may still admit
a legal resize. No intermediate removal or refill is committed.

For resize, move and removal the implant checker uses the committed placement
as its baseline. It considers both footprints and surrounding swaps. A hole
created by removal cannot be treated as a pre-existing violation. Batching
or reordering candidates must preserve the legality of each candidate.

The planner uses adaptive-L1 window growth, ranking, subset search,
request-local caches and baseline-delta acceptance. Caller-deleted fillers
are excluded from the editable placement. The default limits are 512 checker
candidates per planner window and 2048 per repair across snapshots, tiling
alternatives and planner work. The retiler retains up to 16 tilings and
explores up to 100,000 geometric states. A truncated search can return a
complete checked solution. Failure within these bounds does not prove
infeasibility.

Before subset search on a retiling, the engine checks the
preferred assignment and coherent assignments for each VT supported by every
tile. Snapshots are reused by the subsequent search and charged to the same
2048-candidate budget. This prevents one poor seed from starving an immediately
legal uniform-VT layout. The search remains bounded.

### Filler selection

`fillerSetting::addFillerCell` resolves library names, rejects unknown cells,
skips cells with `LibCell::getDontUse()` and keeps the first occurrence of
each physical library ID. If no configured IDs resolve at engine setup, FR
uses the Network masters flagged as fillers. Finalize classification first.

Follow order defaults to enabled. `getFollowOrder()` controls new-filler
ranking, including footprint preference before the tiling cap. Site and
orientation checks filter candidates first. Disabling follow order retains
VT preference. Existing filler swaps require a compatible master of equal
width, height and bottom polarity with a different known VT.

`addAvoidPattern("1:2")` forbids horizontal contact between one-site and
two-site fillers in either order in any shared row. Widths are positive
absolute site counts. A malformed list installs none of its pairs. The rule
checks each new Add against surviving fillers and earlier Adds in the tiling.
It ignores deleted fillers, std cells and pre-existing pairs of unchanged
fillers. Later swaps preserve these widths.

## DePlace integration and commit

DePlace holds Design references and owns Grid, Network and fillerSetting.
Import the catalog and finalize filler settings before `initPlacementDRC()`.
After Grid setup this step refreshes Master and Node classification and
creates the checker. The local tree registers ImplantLayerChecker. The
destination supplies its other rule checkers.

```text
DePlace::isLegal / findLeg
  -> PlacementDRC::checkDRC(temp, x, y, orientation, fillerChanges, overlayChanges)
  -> ImplantLayerChecker::check
  -> lazy FillerRepairEngine::repair(CheckRequest)
  -> ImplantLayerChecker::checkPlaceWithOverlays
  -> other registered DRC checkers validate the finalized filler transaction
```

The ordinary direct-check overload never repairs. With a target and the
implant checker registered, the two-vector overload runs ImplantLayerChecker
first. Other registered checkers receive copies of the final filler result
and the original real Deletes. Rejection or editing either vector fails the
probe. Standalone removal has no target and runs only ImplantLayerChecker.

A direct legal check bypasses FR only with exact coverage and no filler
Deletes. Even an exact, direct-legal filler deletion needs FR to publish
its Delete. `std::call_once` creates the engine lazily. Checker-helper tests
must enable repair explicitly when testing this path.

### Placement search

- `isLegal(inst, master, changes)` checks the original position, including
  size up/down. Its overload with `va` and `diameter` permits relocation.
  For an unchanged footprint it first tries the original position at zero
  radius, then delegates to the LeafCellID path if needed.
- `findLeg(instId, va, diameter, master, changes, rtOrient)` starts at the live
  Network origin. It preserves the Node ID and LeafCellID on the temporary
  replacement. Only success publishes the site orientation and appends the
  filler transaction followed by one std Replace. The Node-pointer overload
  delegates to this path.
- `findLeg(pin, va, diameter, master, changes)` uses the UDM physical pin as
  its anchor. A missing physical term fails the probe. It appends the filler
  transaction and a named std Add. The name `DPL_STD_<row>_<column>_M<LibCellID-index>`
  receives a suffix as needed to avoid live Network names and pending Adds.
  This separate std naming path does inspect instance names.

`findLegAtOrigin` searches a local Node copy. `findLeg` returns core-relative
DBU coordinates or `(-1, -1)`. Search boxes and voltage-area rectangles are
absolute. The search clips widened bounds to the core. Negative diameters
and empty voltage areas fail. Zero diameter for a replacement requires the
aligned old origin. A relocation search tries up to 256 positions per
rectangle. Each FR call has its own checker budget.

Commit the accepted batch once. An existing output prefix stays intact,
but it does not act as an overlay for later probes. Separately accepted
probes have no joint DRC validation. Direct checker callers supply the std
operation themselves and use the returned filler records exactly once.

### Test command

**`test_filler_repair` commits on success.** Use a disposable design for
experiments. The command builds the std record first and appends FR's
complete filler result. It commits only the final transaction.

| Input | Checks and action |
| --- | --- |
| `-inst U1` with no master or `-master {}` | Direct implant check of a movable, ungrouped std deletion with null target. Commit the std Delete and refill. |
| One std with a different-size master or explicit `-diameter` | `probeResize` uses `legalCellInRect` to validate each final placement with all registered checkers. The default extension is zero DBU. |
| Same-size std without a search, or explicit filler overlays | Direct implant check. Retain std identity for replacement or pre-create a named std instance for insertion. |

The command reports the simulated input, final checks and transaction,
then `COMMIT RESULT`. `LEGAL` alone does not establish a successful commit.
The command cleans up a newly created std instance if commit rejects the
batch. The database may retain its allocated ID.

### Commit checks

DePlace checks final target and filler padding together. A body-only tiling
that conflicts with padding can fail before commit. Records use core-relative
coordinates and UDM uses absolute origins.

`DePlace::commit` checks IDs, names, masters, geometry, occupancy, padding
and feasibility before mutation. It rejects duplicate Add names within the
batch. For a filler Add it calls `UnlChange_addCell::feasible()`. Fake UDM
rejects an existing live name here. The destination must verify conflict
handling in the creation hierarchy before actual creation. The engine serial
alone cannot protect against a pre-existing name.

- Standard-cell Add/Replace/Delete updates only Network and Grid. Replace
  preserves the Node pointer and LeafCellID. For Add, the caller first creates
  the named UDM instance with the requested master. Commit resolves its real
  identity without importing its position or orientation. Missing, ambiguous,
  fixed, wrong-master or already imported instances are rejected.
- Filler Add/Replace/Delete updates UDM, Network and Grid. Existing filler
  pre-state must match across those objects. Replace cannot cross the
  standard-cell/filler classification boundary.

Callers own DRC validation, standard-cell UDM lifecycle and connectivity.
Commit rejects invalid batches, including edits to fixed or group-owned
cells. Unexpected exceptions after mutation have no rollback journal.
The local OpenROAD bridge writes to its UDM projection. The tests establish
Node, ID and Pin/Edge stability. Real UDM size-cell port mapping, logical
connectivity and source-ODB writeback still require separate validation.

After import, use Network for std placement, orientation and master, and
Grid for occupancy. The caller's std UDM state may lag. Transform library
overlap shapes using the Node orientation and translate them by its
core-relative origin once.

## Lifetime and concurrency

The engine borrows the checker and caches master geometry, rules, compatibility
and Grid metadata. Each repair reads the current Grid and Network
placement through request-local state. Ordinary committed Add/Replace/Delete
changes are visible to the next repair on the same engine. The serial remains
shared across those calls. Detailed FR logging defaults to off. Set
`FR_VERBOSE=1` before engine construction to trace requests and successful
old/new records. Unset, empty or `0` disables FR traces. The success logger
looks up involved instance names only when enabled. Checker and command
messages have independent output paths.

Concurrent read-only checks and repairs use request-local search/oracle state.
PlacementDRC publishes its process-lifetime shared TBB arena once during
setup. The caller must serialize commits and edits against all placement
readers. Keep Network and Grid consistent with each other and with filler
UDM state. Rebuild the checker and engine when the master catalog, rules,
site geometry or filler settings change. An ordinary ECO commit reuses the
engine and its serial sequence.

## Verification coverage

Tests cover the pure planner, checker/engine integration, fake-UDM runtime with
real infrastructure, and executable DePlace/command transactions. Cases include
one/two-row masters, rotation, exact/non-exact multi-filler coverage, released-site
tiling, Add-plus-Swap repair, configured order/avoid patterns, bounded failure,
engine reuse after commits, concurrency, unchanged checker goldens, and probe
non-mutation. Resize/move tests include partial/disjoint moves, shifted core
coordinates, one/two-row height changes, direct final repair without removal
prechecks, success when standalone removal is unfillable, rejection of staged
Add/Replace inputs, padding rejection, and preserved Node/DB
identity and pin/edge bindings after commit. Integration fixtures cover 50%,
75% and 90% occupied sites. Internal cases also exercise larger mixed-width
standard-cell/filler layouts.
Removal-specific internal cases verify exact one/two-row released-site filling,
multi-height preference, single-height fallback, unfillable areas and budget
exhaustion without partial tilings. These database-free cases test the retiler.
Integration cases exercise the actual null-target remove-only engine API,
orientation, complete filler transactions and unchanged Network/Grid state.
The fake-UDM runtime also removes a two-row standard cell with only one-row-high
filler masters, checking independent filling of both rows against real Grid site
orientations. The database-free helper cannot supply that row/site context.
Runtime regressions cover stale/invalid standard-cell UDM geometry, moved and
resized overlap shapes, shifted-core/padding coordinates, site-selected
orientation and empty pin anchors. The concurrency regression runs 8 workers
on the same two-site removal, with 32 probes per worker and 512 distinct Add
serials per run. The ECO regression repeatedly shrinks a cell, moves its new
filler away and regrows the cell. Each new refill must differ from every
previous one even while the previous filler remains live. See the
[verification record](../src/dpl2/HandOff.md#verification) for commands and
scope. Fake UDM tests cannot establish destination ABI compatibility,
hierarchy-wide name protection or source-ODB writeback.
