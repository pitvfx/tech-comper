#pragma once

#include <QObject>

#include <vector>

#include "tc/render/render_thread.h"

namespace tc::graph {
class Node;
}
namespace tc::render {
class Evaluator;
}

namespace tc::app {

// Measures what open panels show and don't know yet, in the background: the outputs of the nodes
// asked for and the measured values their knobs' expressions read. The values go into the
// evaluator's table, where the rows look them up (Evaluator::knownMeasures).
class MeasureRunner final : public QObject {
    Q_OBJECT
public:
    explicit MeasureRunner(render::Evaluator& evaluator, QObject* parent = nullptr);
    ~MeasureRunner() override;

    // Replaces the running request. `nodes` must stay unchanged until stop() (the edit guard).
    void request(std::vector<const graph::Node*> nodes, double frame);
    // Cancels and waits (a strip at most): afterwards nothing here reads the nodes.
    void stop();
    bool busy() const { return thread_.busy(); }

Q_SIGNALS:
    // One of the nodes is done (also when measuring failed: its rows keep their dash).
    void measured();

private:
    render::Evaluator& evaluator_;
    render::RenderThread thread_;
};

}  // namespace tc::app
