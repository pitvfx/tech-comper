#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

#include "fixtures/constant.h"
#include "fixtures/multiply.h"
#include "tc/graph/graph.h"
#include "tc/nodes/expression.h"

using tc::core::Box2i;

namespace {

struct Recorder final : tc::graph::GraphListener {
    std::vector<std::string> events;
    void nodeAdded(tc::graph::Node& n) override { events.push_back("added " + n.name()); }
    void nodeRemoved(tc::graph::Node& n) override { events.push_back("removed " + n.name()); }
    void nodeChanged(tc::graph::Node& n) override { events.push_back("changed " + n.name()); }
    void connectionChanged(tc::graph::Node& n, int i) override { events.push_back("connect " + n.name() + "." + std::to_string(i)); }
    void nodeMoved(tc::graph::Node& n) override { events.push_back("moved " + n.name()); }
};

}  // namespace

TEST_CASE("Graph: unique names, find, rename", "[graph]") {
    tc::graph::Graph g;
    auto& a = g.create<tc::fixtures::Constant>(Box2i{0, 0, 8, 8}, std::array{1.0f, 1.0f, 1.0f, 1.0f});
    auto& b = g.create<tc::fixtures::Constant>(Box2i{0, 0, 8, 8}, std::array{1.0f, 1.0f, 1.0f, 1.0f});
    auto& m = g.create<tc::fixtures::Multiply>(2.0f);
    CHECK(a.name() == "Constant1");
    CHECK(b.name() == "Constant2");
    CHECK(m.name() == "Multiply1");
    CHECK(g.find("Constant2") == &b);
    CHECK(g.find("nope") == nullptr);
    CHECK(g.rename(a, "plate"));
    CHECK_FALSE(g.rename(b, "plate"));
    CHECK_FALSE(g.rename(b, ""));
    CHECK(g.rename(a, "plate"));  // its own name: fine
    CHECK(g.create<tc::fixtures::Constant>(Box2i{0, 0, 8, 8}, std::array{1.0f, 1.0f, 1.0f, 1.0f}).name() == "Constant1");  // freed
    CHECK(g.nodes().size() == 4);
}

TEST_CASE("Graph: connect, cycles, remove, listeners", "[graph]") {
    tc::graph::Graph g;
    Recorder rec;
    g.addListener(&rec);
    auto& c = g.create<tc::fixtures::Constant>(Box2i{0, 0, 8, 8}, std::array{1.0f, 1.0f, 1.0f, 1.0f});
    auto& m1 = g.create<tc::fixtures::Multiply>(2.0f);
    auto& m2 = g.create<tc::fixtures::Multiply>(3.0f);
    CHECK(g.connect(m1, 0, &c));
    CHECK(g.connect(m2, 0, &m1));
    CHECK_FALSE(g.connect(m1, 0, &m2));  // m2 reads m1: a cycle
    CHECK_FALSE(g.connect(m1, 0, &m1));
    CHECK_FALSE(g.connect(m1, 1, &c));   // no such input
    tc::graph::Graph other;
    auto& stranger = other.create<tc::fixtures::Multiply>(1.0f);
    CHECK_FALSE(g.connect(m1, 0, &stranger));
    CHECK(m1.input(0) == &c);
    g.setPosition(m2, 10.0, -5.0);
    CHECK(g.position(m2).x == 10.0);
    CHECK(g.position(m1).y == 0.0);

    g.remove(m1);  // m2's input goes to null first
    CHECK(m2.input(0) == nullptr);
    CHECK(g.size() == 2);
    CHECK(rec.events == std::vector<std::string>{"added Constant1", "added Multiply1", "added Multiply2", "connect Multiply1.0",
                                                 "connect Multiply2.0", "moved Multiply2", "connect Multiply2.0", "removed Multiply1"});
    g.removeListener(&rec);
    g.remove(c);
    CHECK(rec.events.size() == 8);
}

TEST_CASE("Graph: an Expression's inputs follow its script, connections by name", "[graph][expr]") {
    tc::graph::Graph g;
    Recorder rec;
    auto& plate = g.create<tc::fixtures::Constant>(Box2i{0, 0, 8, 8}, std::array{1.0f, 1.0f, 1.0f, 1.0f});
    auto& e = g.create<tc::nodes::Expression>();
    g.addListener(&rec);
    REQUIRE(e.setSource("input plate;\nout = plate(x, y);").empty());
    CHECK(e.inputCount() == 1);
    CHECK(e.inputLabel(0) == "plate");
    CHECK(g.connect(e, 0, &plate));
    REQUIRE(e.setSource("input matte, plate;\nout = plate(x, y) * matte(x, y).a;").empty());
    CHECK(e.inputLabel(0) == "matte");
    CHECK(e.input(1) == &plate);  // the connection followed its name
    CHECK(rec.events == std::vector<std::string>{"changed Expression1", "connect Expression1.0", "changed Expression1"});
    // Downstream of the Expression can't feed it.
    auto& m = g.create<tc::fixtures::Multiply>(2.0f);
    CHECK(g.connect(m, 0, &e));
    CHECK_FALSE(g.connect(e, 0, &m));
}
