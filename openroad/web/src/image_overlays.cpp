// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "image_overlays.h"

#include <algorithm>
#include <utility>
#include <vector>

#include "dbDescriptors.h"
#include "odb/db.h"
#include "script_view.h"
#include "tile_generator.h"
#include "web/core.h"
#include "web/heatMap.h"

namespace web {

ImageOverlays buildImageOverlays(ScriptView::Frame frame)
{
  ImageOverlays overlays;

  // HeatMapRenderer::drawObjects, the bins first, under everything else.
  if (frame.heat_map != nullptr) {
    overlays.passes.emplace_back([heat_map = frame.heat_map](Painter& painter) {
      heat_map->ensureMap();
      paintHeatMap(*heat_map, painter);
    });
    overlays.legends.emplace_back(
        [heat_map = frame.heat_map](Painter& painter) {
          paintHeatMapLegend(*heat_map, painter);
        });
  }

  // RenderThread::draw: the renderers' drawLayer for each visible layer, then
  // their drawObjects, under the selection, each judging its own controls by
  // the image's options.  Unlike Qt, every drawLayer lands above all the
  // layers' shapes.  The heat maps' renderers are left out: the image's heat
  // map is drawn above.  With a Qt window open, Qt draws the renderers.
  if (frame.draw_renderers) {
    overlays.passes.emplace_back(
        [controls = std::move(frame.renderer_controls),
         layers = std::move(frame.renderer_layers)](Painter& painter) {
          const ScriptView::ImageRendererControls scope(controls.get());
          Gui* gui = Gui::get();
          std::vector<Renderer*> renderers;
          for (Renderer* renderer : gui->renderers()) {
            if (!gui->isHeatMapRenderer(renderer)) {
              renderers.push_back(renderer);
            }
          }
          for (odb::dbTechLayer* layer : layers) {
            for (Renderer* renderer : renderers) {
              painter.saveState();
              renderer->drawLayer(layer, painter);
              painter.restoreState();
            }
          }
          for (Renderer* renderer : renderers) {
            painter.saveState();
            renderer->drawObjects(painter);
            painter.restoreState();
          }
        });
  }

  // DRCRenderer::drawObjects, which Qt draws among the renderers, before the
  // selection.
  if (frame.markers != nullptr) {
    overlays.passes.emplace_back([markers = frame.markers](Painter& painter) {
      static_cast<const DbMarkerDescriptor*>(
          Gui::get()->getDescriptor<odb::dbMarker*>())
          ->paintMarkers(markers, painter);
    });
  }

  // RenderThread::drawSelected.
  if (!frame.selection.empty()) {
    overlays.passes.emplace_back(
        [selection = std::move(frame.selection)](Painter& painter) {
          for (const Selected& selected : selection) {
            selected.highlight(painter, Painter::kHighlight);
          }
        });
  }

  // RenderThread::drawHighlighted: each group in its own color, filled.
  const bool any_highlight = std::ranges::any_of(
      frame.highlights,
      [](const SelectionSet& group) { return !group.empty(); });
  if (any_highlight) {
    overlays.passes.emplace_back(
        [highlights = std::move(frame.highlights)](Painter& painter) {
          for (int group = 0; group < kNumHighlightSet; ++group) {
            const Painter::Color& color = Painter::kHighlightColors[group];
            for (const Selected& highlighted : highlights[group]) {
              highlighted.highlight(painter, color, 1, color);
            }
          }
        });
  }

  return overlays;
}

}  // namespace web
