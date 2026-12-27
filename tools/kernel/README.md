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

## no-protobuf

Whether the controller needs protobuf, or only uses its types as plain data.
`protocol.pb.h` here is a hand-written header of plain structs with the accessors
that the generated one has. `run.sh` builds the controller's source files
against it, unedited (19 at `5649cba`; 20 after step 4 adds
`provider/value_codec.cpp`; 22 after step 5 adds `provider/device_codec.cpp`
and `provider/health_codec.cpp`), with up to 18 of their unit test files, and
runs them.

```bash
tools/kernel/no-protobuf/run.sh build/ci-linux-release [<checkout>]
```

At `5649cba` that is 17 test files and 403 tests, and all pass. A test file that
uses the real provider session needs protobuf, so it is left out, and the script
says which. Since #1005 that is the router's own, `call_router_test.cpp`, so a
later commit runs fewer tests and tells less.

It shows that these files compile without protobuf and pass these tests. It says
nothing about what the tests do not reach, another platform, or speed.

## explore

Whether the authority the RFC proposes (D4) can be checked as the C++ that ships
(D5). `authority.hpp` is a prototype of it, and `explore.cpp` takes it through
every state it can reach by the actions of `tla/ModeDispatch.tla`, checking that
model's invariants. It takes about 40 s, and exits 1 if a count or a result below
is no longer what it finds.

```bash
cd tools/kernel/explore
g++ -std=c++20 -O2 explore.cpp -o explore && ./explore
```

| Rules | Hook before the commit | Hook after it | Invariants |
| --- | --- | --- | --- |
| The model's | 1,113,765 states | 1,187,868 states | hold |
| The code's, which are stricter | 2,246,082 states | 2,299,170 states | hold |

The first row is what TLC finds for the model, as pinned in `tla/check.py`. Equal
counts are strong evidence that the two agree, not a proof.

Under the code's rules, the invariant about a settled machine waits for the stop
to finish as well, which the model does not ask. The program then drops nine rules
one at a time: seven break an invariant, and two do not.

The calls explored are the tree's, and the hook's on leaving AUTO, with one
provider, the modes and the stop. `authority.hpp` also judges an operator's call
and a safe-state call, but the model has no action for either, so nothing here
tests that. There is no device loss and no stop chain. A check and the send after
it are one step, so it says nothing about what can happen between them. Step 9 of
the RFC writes the real one, and has CI explore that.
