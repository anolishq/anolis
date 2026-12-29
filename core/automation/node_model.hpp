#pragma once

#include <string>

namespace anolis {
namespace automation {

/// The nodes Anolis registers, as the `<TreeNodesModel>` XML a tree editor
/// reads: names, kinds and ports. BehaviorTree.CPP's own nodes are left out: an
/// editor has them, and they follow the linked version, not this contract. The
/// text is the same on every run: nodes by name, and each node's ports inputs
/// first, then outputs, by name.
std::string node_model_xml();

}  // namespace automation
}  // namespace anolis
