# Kernel RFC evidence

The scripts behind the figures in
[the kernel RFC](../../docs/rfcs/kernel.md), except those it counted by hand. CI
does not run anything here.

Its cost per call, 190 allocations with one device and 631 with 64, was measured
at `5649cba` with an early form of `tests/benchmark`, which CI does run. That one
expects 204 and 645 today: #1005 added two, and it has the event emitter that the
runtime always has.

**Status: non-normative.** Nothing in the runtime uses these files. They show what
the code was like when the RFC was written, and that its central idea can be
checked. The RFC measured anolis at `5649cba`.

## structure.py

How the folders of `core/` depend on each other, from their includes.

```bash
python3 tools/kernel/structure.py              # this checkout
python3 tools/kernel/structure.py <checkout>   # another one, at another commit
```

At `5649cba` it gives 87 files, 23,789 lines, one loop through 9 of 13 folders
that holds 21,585 lines, and 9 includes that point the wrong way. The order of the
folders that decides "wrong" is `LAYERS` in the script. Step 3 of the RFC removed
those nine (#1080): after it, the script finds no loop. `.ci/check-core-layers.py`
holds the same order and refuses a new wrong-way include in CI. Files directly in
`core/` are a module of their own, the lowest.

It reads includes, not what the code does with them, so it shows coupling between
files and not whether a dependency is needed.

## no-protobuf (retired)

Whether the controller needed protobuf, or only used its types as plain data.
`run.sh` built the controller's source files against a hand-written stand-in for
the generated header. At `5649cba` that was 19 source files and 17 of their test
files, and all 403 tests passed. Kernel step 5 (#1101) retired it: since then no
file in `core/` outside `provider/` names protobuf, which `structure.py` shows
directly. It is in the history at `868f0b9`.

## explore

Whether the authority the RFC proposes (D4) can be checked as the C++ that ships
(D5). `authority.hpp` is a prototype of it, and `explore.cpp` takes it through
every state it can reach by the actions of `tla/ModeDispatch.tla`, checking that
model's invariants. It takes about five minutes, and exits 1 if a count or a result below
is no longer what it finds.

```bash
cd tools/kernel/explore
g++ -std=c++20 -O2 explore.cpp -o explore && ./explore
```

| Rules | Hook before the commit | Hook after it | Invariants |
| --- | --- | --- | --- |
| The code's | 13,318,879 states | 13,505,847 states | hold |

These are what TLC finds for the model, as pinned in `tla/check.py`: since kernel
step 9 (#1208) the model has the code's rules, the invariant about a settled
machine waits for the stop to finish as well, and both judge the stop mark (#1196). Since #1222 both have the stop's
own request for FAULT, and keep a state and the one with the two ordinary callers swapped as one, as TLC's
`SYMMETRY` does. Until then the model's rules were
looser, and the program also explored those, reaching TLC's counts of the time
(1,113,765 and 1,187,868). Equal counts are strong evidence that the two agree, not
a proof.

The program then drops thirteen rules one at a time: ten break an invariant, and
three do not. Dropping the stop mark's rule breaks `NothingFromBeforeAStopActs`;
a stop's FAULT request that marks nothing (#1222) breaks `FaultAlwaysCommits`;
a ladder that turns the output off only from AUTO (#1195) breaks
`SafeWhileStopHolds`; letting the IDLE gate refuse a FAULT hook's call (#1207)
breaks nothing.

The calls explored are the tree's, and the hook's on leaving AUTO, with one
provider, the modes, the stop and its mark. `authority.hpp` also judges an operator's call
and a safe-state call, but the model has no action for either, so nothing here
tests that. There is no device loss and no stop chain. A check and the send after
it are one step, so it says nothing about what can happen between them. Step 9 of
the RFC writes the real one, and has CI explore that.
