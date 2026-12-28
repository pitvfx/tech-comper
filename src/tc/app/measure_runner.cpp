#include "tc/app/measure_runner.h"

#include <QMetaObject>

#include <exception>
#include <utility>

#include "tc/graph/knob.h"
#include "tc/graph/measure.h"
#include "tc/graph/node.h"
#include "tc/render/evaluator.h"

namespace tc::app {

MeasureRunner::MeasureRunner(render::Evaluator& evaluator, QObject* parent) : QObject(parent), evaluator_(evaluator) {}

MeasureRunner::~MeasureRunner() { stop(); }

void MeasureRunner::stop() { thread_.stop(); }
void MeasureRunner::cancel() { thread_.cancel(); }

void MeasureRunner::request(std::vector<const graph::Node*> nodes, double frame) {
    if (nodes.empty()) return;
    thread_.submit([this, nodes = std::move(nodes), frame](const std::atomic<bool>& cancel) {
        for (const graph::Node* node : nodes) {
            graph::RenderContext ctx;
            ctx.frame = frame;
            ctx.cancel = &cancel;
            ctx.background = true;
            // One that fails (a missing file) leaves the others their turn.
            QString error;
            auto attempt = [&error](auto&& run) {
                try {
                    run();
                } catch (const graph::RenderCancelled&) {
                    throw;
                } catch (const std::exception& e) {
                    if (error.isEmpty()) error = QString::fromUtf8(e.what());
                }
            };
            attempt([&] {
                if (node->measurable()) (void)evaluator_.measure(*node, ctx);
            });
            ctx.measures = &evaluator_.renderingMeasures();
            for (int k = 0; k < node->knobCount(); ++k) {
                const graph::Knob* knob = node->knobAt(k);
                if (!knob) continue;
                for (int i = 0; i < knob->components(); ++i)
                    if (knob->reachesOutput(i)) attempt([&] { (void)knob->value(frame, i, &ctx); });
            }
            ctx.throwIfCancelled();
            QMetaObject::invokeMethod(this, [this, id = quint64(node->id()), error] { Q_EMIT measured(id, error); }, Qt::QueuedConnection);
        }
    });
}

}  // namespace tc::app
