// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include "image_overlays.h"

#include <algorithm>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "dbDescriptors.h"
#include "odb/db.h"
#include "renderer_controls.h"
#include "script_view.h"
#include "tile_generator.h"
#include "web/core.h"
#include "web/heatMap.h"

namespace web {

namespace {

// A heat map in a saved image.  The shared controls' heat map is painted as a
// Qt paint would, under the shared controls, so its show/hide state and the
// callbacks that keep its map current follow those controls, and its map is
// reused from image to image.  One only the image turns on is built for the
// image alone (drawMapForImage), leaving that state as it was.
void drawHeatMap(Renderer& renderer,
                 HeatMapDataSource& heat_map,
                 const RendererControls& controls,
                 Painter& painter)
{
  const std::string path
      = std::string(kHeatMapGroup) + "/" + heat_map.getName();
  const bool in_image = controls.check(path);
  const ScriptView::ImageRendererControls shared(nullptr);
  const bool in_shared = Gui::get()->checkRendererControl(path);
  if (in_shared) {
    if (in_image) {
      renderer.drawObjects(painter);
    }
    return;
  }
  // Off in the shared controls: hides it if it was shown, draws nothing.
  renderer.drawObjects(painter);
  if (in_image) {
    heat_map.drawMapForImage(painter);
  }
}

}  // namespace

ImageOverlays buildImageOverlays(ScriptView::Frame frame)
{
  ImageOverlays overlays;

  // RenderThread::draw: the renderers' drawLayer for each visible layer, then
  // their drawObjects, under the selection, each judging its own controls by
  // the image's options.  With a Qt window open, Qt draws them instead.
  if (frame.draw_renderers) {
    // With debug_renderers on and the web server's hook installed, the
    // tiles already drew every renderer but the heat maps, in both passes and
    // by the image's controls (TileVisibility::renderer_controls).
    const bool tiles_drew_renderers
        = frame.vis.debug_renderers && TileGenerator::rendererHooksInstalled();
    overlays.passes.emplace_back([controls = std::move(frame.renderer_controls),
                                  layers = std::move(frame.renderer_layers),
                                  tiles_drew_renderers](Painter& painter) {
      const ScriptView::ImageRendererControls scope(controls.get());
      Gui* gui = Gui::get();
      // A console session gets no MainWindow::setBlock: bring the heat maps
      // onto the design loaded since.
      gui->getHeatMaps();
      const std::set<Renderer*>& renderers = gui->renderers();
      if (!tiles_drew_renderers) {
        for (odb::dbTechLayer* layer : layers) {
          for (Renderer* renderer : renderers) {
            if (gui->isHeatMapRenderer(renderer)) {
              continue;
            }
            painter.saveState();
            renderer->drawLayer(layer, painter);
            painter.restoreState();
          }
        }
      }
      for (Renderer* renderer : renderers) {
        painter.saveState();
        if (HeatMapDataSource* heat_map = gui->getHeatMapOf(renderer)) {
          drawHeatMap(*renderer, *heat_map, *controls, painter);
        } else if (!tiles_drew_renderers) {
          renderer->drawObjects(painter);
        }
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
