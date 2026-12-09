#pragma once
// Vertex-colour helpers shared by TpoOverlayRenderer's translation units (render thread).
#include "TpoProfileModel.hpp"
#include <QColor>
#include <QMatrix4x4>
#include <QSGGeometryNode>
#include <QSGTransformNode>
#include <QSGVertexColorMaterial>
#include <algorithm>
#include <cmath>

namespace tpo_draw {
inline const QColor kDarkText(18, 22, 28);

inline QColor qcolor(const tpo::Rgba& c, double alpha) {
    return QColor(c.r, c.g, c.b, static_cast<int>(std::lround(std::clamp(alpha, 0.0, 1.0) * 255.0)));
}

inline QSGGeometryNode* colorNode() {
    auto* node = new QSGGeometryNode();
    auto* geometry = new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0);
    geometry->setDrawingMode(QSGGeometry::DrawTriangles);
    geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
    node->setGeometry(geometry);
    node->setFlag(QSGNode::OwnsGeometry, true);
    node->setMaterial(new QSGVertexColorMaterial());
    node->setFlag(QSGNode::OwnsMaterial, true);
    return node;
}

inline void setTransform(QSGTransformNode* node, double tx, double ty) {
    QMatrix4x4 matrix;
    matrix.translate(static_cast<float>(tx), static_cast<float>(ty));
    node->setMatrix(matrix);
    node->markDirty(QSGNode::DirtyMatrix);
}

inline void setVertex(QSGGeometry::ColoredPoint2D& v, float x, float y, const tpo::Rgba& c) {
    // QSGVertexColorMaterial expects premultiplied colour.
    const int a = c.a;
    v.set(x, y,
          static_cast<uchar>(c.r * a / 255),
          static_cast<uchar>(c.g * a / 255),
          static_cast<uchar>(c.b * a / 255),
          static_cast<uchar>(a));
}

inline void writeQuad(QSGGeometry::ColoredPoint2D* v, float x0, float y0, float x1, float y1,
                      const tpo::Rgba& c) {
    setVertex(v[0], x0, y0, c);
    setVertex(v[1], x1, y0, c);
    setVertex(v[2], x0, y1, c);
    setVertex(v[3], x0, y1, c);
    setVertex(v[4], x1, y0, c);
    setVertex(v[5], x1, y1, c);
}
} // namespace tpo_draw
