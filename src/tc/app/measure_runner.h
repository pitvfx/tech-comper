#pragma once

#include <QObject>
#include <QString>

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
    // Cancels without waiting (the nodes may still be read for a moment).
    void cancel();
    bool busy() const { return thread_.busy(); }

Q_SIGNALS:
    // The node with this id is done. `error`: why something couldn't be measured (its rows keep
    // their dash), or empty.
    void measured(quint64 node, const QString& error);

private:
    render::Evaluator& evaluator_;
    render::RenderThread thread_;
};

}  // namespace tc::app
