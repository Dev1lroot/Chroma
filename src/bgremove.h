#pragma once

#include <QImage>
#include <QPointF>
#include <QVector>

// Automatic background removal: models the background from the image border (or from what lies outside a hint
// mask), separates the subject with an iterated graph cut (GrabCut-style colour models + edge-aware smoothness),
// then refines the edge at full resolution with a colour guided filter and removes the background's colour
// bleeding from the soft edge pixels.

struct BgRemoveOptions {
    enum View { Overlay, Mask, Result };
    enum Edges { EdgesAuto, EdgesAll, EdgesNotBottom };
    double threshold = 50;     // 0..100: higher removes more (biases the cut towards background)
    int softness = 2;          // edge refinement radius in px (0 = hard, aliased-free cut only)
    int specks = 2;            // drop subject pieces smaller than this % of the largest one (0 = keep all)
    bool decontaminate = true; // strip the background colour out of semi-transparent edge pixels
    int edges = EdgesAuto;     // which image edges are trusted to be background
    int view = Result;         // Overlay / Mask are previews of the threshold, Result is the cut-out
    // background anchors (document pixels) the user is sure about: each one removes the region of similar colour
    // it sits in, even when the subject encloses it, and they teach the local background colour (lighting,
    // gradients, shadows) between them
    QVector<QPointF> anchors;
};

// src: Format_ARGB32 (straight alpha). hint: optional Alpha8 document-sized mask; when given, everything outside
// it is background and the subject is searched inside it. dst receives the result (Format_ARGB32, same size).
void removeBackground(const QImage &src, QImage &dst, const QImage &hint, const BgRemoveOptions &o);

// The soft foreground alpha (Alpha8, src sized) that removeBackground would apply, for tests and tools.
QImage backgroundRemovalAlpha(const QImage &src, const QImage &hint, const BgRemoveOptions &o);
