#pragma once

#include "mesh_data.h"
#include "pen_fill.h"
#include <QSet>

namespace gui {

struct MeshEditEdge {
    PenBoundarySegment curve;
    int first = -1;
    int last = -1;
};

class MeshEditEdgeCache {
public:
    void update(const fls::scene::MeshData &mesh, bool topologyChanged);
    const QVector<MeshEditEdge> &edges() const { return edges_; }
    const QPainterPath &loopPath(int loop) const { return loops_.at(loop).path(); }

private:
    struct Source {
        int loop = 0;
        int span = 0;
        bool reversed = false;
    };

    QVector<PenPathCache> loops_;
    QVector<Source> sources_;
    QVector<MeshEditEdge> edges_;
};

QVector<MeshEditEdge> meshEditEdges(const fls::scene::MeshData &mesh);
void materializeMeshHandles(fls::scene::MeshData &mesh);
bool translateMeshVertices(fls::scene::MeshData &mesh, const QSet<int> &vertices, const QPointF &delta);
bool setMeshEdgeHandle(fls::scene::MeshData &mesh, int first, int last, int vertex, const QPointF &control);
int splitMeshEdge(fls::scene::MeshData &mesh, const MeshEditEdge &edge, double parameter);
bool removeMeshVertices(fls::scene::MeshData &mesh, const QSet<int> &vertices, QString *error = nullptr);

} // namespace gui
