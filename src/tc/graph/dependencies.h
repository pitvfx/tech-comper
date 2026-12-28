#pragma once

#include <string_view>
#include <vector>

#include "tc/graph/measure.h"

// What depends on what, once knob expressions may name measured outputs (`stats.whites`): those need
// the source node's image (its measure block reads the same inputs and knobs its pixels do), while a
// reference to a plain knob needs only that knob. Followed per knob component, so two nodes may
// refer to each other as long as no value needs itself.
namespace tc::graph {

class Knob;

struct Dependency {
    const Node* node = nullptr;
    const Knob* knob = nullptr;  // null: the node's image (and its outputs)
    int component = 0;
    bool operator==(const Dependency&) const = default;
};

// `from` needs `target`, directly or through others (true when they are the same).
bool reaches(const Dependency& from, const Dependency& target);
// As reaches, following only knobs' references to knobs.
bool reachesByKnobs(const Dependency& from, const Dependency& target);
// The nodes whose images `node`'s image needs, itself included.
std::vector<const Node*> upstreamOf(const Node& node);
// The node's output `name`, or null.
const NodeOutput* findOutput(const Node& node, std::string_view name);

// Memoised while core::editEpoch() is unchanged (asked per knob and strip):
// component `component` of `knob` (of node `owner`) may read an output of `source`: that doesn't
// make a value need itself. (A loop is refused when it is made; one that slips through, in a scene
// file or a script edit, reads the knob's own value.)
bool outputResolves(const Node& owner, const Knob& knob, int component, const Node& source);
// The component's expression names an output, directly or through other knobs.
bool reachesOutput(const Node& owner, const Knob& knob, int component);

}  // namespace tc::graph
