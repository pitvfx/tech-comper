#include "tc/graph/dependencies.h"

#include <functional>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "tc/core/edit_epoch.h"
#include "tc/graph/graph.h"
#include "tc/graph/knob.h"

namespace tc::graph {

namespace {

struct DependencyHash {
    std::size_t operator()(const Dependency& d) const {
        const auto mix = [](std::size_t h, std::size_t v) { return (h ^ v) * 0x9e3779b97f4a7c15ull; };
        return mix(mix(std::hash<const void*>{}(d.node), std::hash<const void*>{}(d.knob)), static_cast<std::size_t>(d.component));
    }
};

// What the references of a knob component name: knob components, and images of measured nodes.
template <class Fn>
void references(const Dependency& d, Fn&& fn) {
    const KnobExpr* e = d.component >= 0 && d.component < d.knob->components() ? d.knob->parsedExpression(d.component) : nullptr;
    if (!e) return;
    for (const KnobExpr::Ref& r : e->refs()) {
        const Node* n = r.node.empty() ? d.node : d.node->graph() ? d.node->graph()->find(r.node) : nullptr;
        if (!n) continue;
        if (const Knob* k = n->findKnob(r.knob)) fn(Dependency{n, k, r.component >= 0 ? r.component : d.component});
        else if (findOutput(*n, r.knob)) fn(Dependency{n});
    }
}

// Visits `from` and everything it needs, once each; stops when visit returns false.
template <class Visit>
void walk(const Dependency& from, Visit&& visit, bool images = true) {
    std::vector<Dependency> todo{from};
    std::unordered_set<Dependency, DependencyHash> seen;
    while (!todo.empty()) {
        const Dependency d = todo.back();
        todo.pop_back();
        if (!seen.insert(d).second) continue;
        if (!visit(d)) return;
        if (d.knob) {
            references(d, [&](const Dependency& r) {
                if (images || r.knob) todo.push_back(r);
            });
            continue;
        }
        for (int i = 0; i < d.node->inputCount(); ++i)
            if (const Node* in = d.node->input(i)) todo.push_back({in});
        for (int k = 0; k < d.node->knobCount(); ++k) {
            const Knob* knob = d.node->knobAt(k);
            if (!knob->hasExpression()) continue;
            for (int c = 0; c < knob->components(); ++c)
                if (knob->parsedExpression(c)) todo.push_back({d.node, knob, c});
        }
    }
}

// Answers by question while nothing was edited.
struct Memo {
    struct Key {
        Dependency at;
        const Node* source;  // null: reachesOutput
        bool operator==(const Key&) const = default;
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const { return DependencyHash{}(k.at) ^ (std::hash<const void*>{}(k.source) << 1); }
    };
    std::mutex mutex;
    std::uint64_t epoch = 0;
    std::unordered_map<Key, bool, KeyHash> answers;

    template <class Fn>
    bool get(const Key& key, Fn&& compute) {
        const std::uint64_t now = core::editEpoch();
        {
            const std::lock_guard lock(mutex);
            if (epoch != now) {
                answers.clear();
                epoch = now;
            }
            if (const auto it = answers.find(key); it != answers.end()) return it->second;
        }
        const bool v = compute();
        const std::lock_guard lock(mutex);
        if (epoch == now) answers.emplace(key, v);
        return v;
    }
};
Memo& memo() {
    static Memo* m = new Memo;  // never destroyed: nodes may outlive static objects
    return *m;
}

}  // namespace

bool reaches(const Dependency& from, const Dependency& target) {
    bool found = false;
    walk(from, [&](const Dependency& d) {
        // An image needs every knob of its node, also those walk() skips (without an expression).
        found = d == target || (target.knob && !d.knob && d.node == target.node);
        return !found;
    });
    return found;
}

bool reachesByKnobs(const Dependency& from, const Dependency& target) {
    bool found = false;
    walk(from, [&](const Dependency& d) { return !(found = d == target); }, false);
    return found;
}

std::vector<const Node*> upstreamOf(const Node& node) {
    std::vector<const Node*> out;
    walk({&node}, [&](const Dependency& d) {
        if (!d.knob) out.push_back(d.node);
        return true;
    });
    return out;
}

const NodeOutput* findOutput(const Node& node, std::string_view name) {
    if (const Measurable* m = node.measurable())
        for (const NodeOutput& o : m->outputs())
            if (o.name == name) return &o;
    return nullptr;
}

bool outputResolves(const Node& owner, const Knob& knob, int component, const Node& source) {
    const Dependency at{&owner, &knob, component};
    return memo().get({at, &source}, [&] { return !reaches({&source}, at); });
}

bool reachesOutput(const Node& owner, const Knob& knob, int component) {
    if (component < 0 || component >= knob.components() || !knob.parsedExpression(component)) return false;
    const Dependency at{&owner, &knob, component};
    return memo().get({at, nullptr}, [&] {
        bool found = false;
        walk(at, [&](const Dependency& d) { return !(found = d.knob == nullptr); });
        return found;
    });
}

}  // namespace tc::graph
