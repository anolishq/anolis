# Node Model Baseline

Status: Locked.

## Purpose

Name the behavior tree nodes the runtime registers, with their kinds and ports,
so an editor can offer them, draw them and save a tree the runtime loads.

## Canonical Artifacts

1. Node model: `schemas/automation/node-model.xml`
2. Source: `anolis-runtime --dump-node-model` (`core/automation/node_model.cpp`)
3. Drift test, on Linux: the CTest `node_model.dump`
   (`tests/contracts/node-model/check-dump.cmake`)
4. Validator: `tests/contracts/node-model/validate-node-model.py`
5. Page made from the model: [Automation nodes](../automation-nodes.md), by
   `tools/node-model-docs.py`

## Locked Behavior Summary

1. The file is the `<root BTCPP_format="4"><TreeNodesModel>` XML that
   BehaviorTree.CPP writes and Groot2 reads.
2. It lists the nodes Anolis registers and no others. BehaviorTree.CPP's own
   nodes, such as `Sequence`, are left out: an editor for BehaviorTree.CPP has
   them already, and they change with the linked version and not with Anolis.
3. Each node has its kind (`Action` or `Condition`), its `ID`, and one element
   per port: `input_port` or `output_port`, with `name`, `type`, a `default` where
   the port has one, and a description as its text.
4. Nodes are in order of name. A node's ports are inputs first, then outputs,
   each in order of name. Groot2 draws ports and writes attributes in this order.
5. `type` is the C++ name on Linux: `long` is a 64-bit integer.
6. A port with no `default` is not always required. Its description or
   [Automation](../automation.md#custom-bt-nodes-runtime) says when it may be
   left out.
7. The dump is the same bytes on every run, and is the committed file on Linux.
   A build for Windows names the 64-bit integer otherwise.

The model is not on the HTTP API, which carries no behavior tree vocabulary.

## Compatibility Rule

The model has no version of its own: it is versioned by the release that carries
it.

1. Breaking, with a `**Breaking:**` changelog entry: removing or renaming a node
   or a port, changing a node's kind, changing a port's direction or type, changing
   a default so that a tree behaves differently, or adding an input a tree must set.
   Each can make a tree that loaded be refused, run differently or be read
   differently by an editor.
2. Not breaking: a new output, a new input a tree may leave out, and a changed
   description.
3. A new node is not breaking either, with one exception. BehaviorTree.CPP refuses
   a file with a `<BehaviorTree>` or `<SubTree>` whose `ID` is the name of a
   registered node, so a file that already uses the new name for a tree no longer
   loads until that tree is renamed. The changelog names each new node for that
   reason.

## Validation Gates

1. `ctest --test-dir build/<preset> -R node_model`
2. `python3 tests/contracts/node-model/validate-node-model.py`, and with
   `--runtime-bin <path>` to compare it with a runtime
3. `python3 tools/node-model-docs.py --check`

## Distribution

Each release carries `anolis-<version>-node-model-schema.tar.gz`, with the model,
this baseline and the validator, and `node-model-schema-manifest.json` with its
SHA-256.

## Change Rule

Change a node in `core/automation/bt_nodes.cpp`, then update the model and the page
in the same change:

```bash
build/<preset>/core/anolis-runtime --dump-node-model > schemas/automation/node-model.xml
python3 tools/node-model-docs.py
```
