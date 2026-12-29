#include "automation/node_model.hpp"

#include <behaviortree_cpp/bt_factory.h>
#include <behaviortree_cpp/xml_parsing.h>
#include <tinyxml2.h>

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "automation/bt_nodes.hpp"

namespace anolis {
namespace automation {

std::string node_model_xml() {
    BT::BehaviorTreeFactory factory;
    register_nodes(factory);
    // BehaviorTree.CPP writes the nodes by name, but each node's ports in the
    // order of a hash map, which an editor then draws and saves them in.
    tinyxml2::XMLDocument doc;
    if (doc.Parse(BT::writeTreeNodesModelXML(factory).c_str()) != tinyxml2::XML_SUCCESS) {
        throw std::runtime_error(std::string("BehaviorTree.CPP wrote a node model that is not XML: ") + doc.ErrorStr());
    }
    const auto position = [](const tinyxml2::XMLElement *port) {
        const std::string_view direction = port->Name();
        const int rank = direction == "input_port" ? 0 : direction == "inout_port" ? 1 : 2;
        const char *name = port->Attribute("name");
        return std::pair(rank, std::string_view(name != nullptr ? name : ""));
    };
    auto *model = doc.RootElement()->FirstChildElement("TreeNodesModel");
    for (auto *node = model->FirstChildElement(); node != nullptr; node = node->NextSiblingElement()) {
        std::vector<tinyxml2::XMLElement *> ports;
        for (auto *port = node->FirstChildElement(); port != nullptr; port = port->NextSiblingElement()) {
            ports.push_back(port);
        }
        std::ranges::sort(ports, {}, position);
        for (auto *port : ports) {
            node->InsertEndChild(port);  // moves it
        }
    }
    tinyxml2::XMLPrinter printer;
    doc.Print(&printer);
    return printer.CStr();
}

}  // namespace automation
}  // namespace anolis
