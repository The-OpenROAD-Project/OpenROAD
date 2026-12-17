// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "odb/db.h"
#include "odb/geom.h"

namespace grt {
class RoutingCongestion;
}

namespace utl {
class Logger;
}

namespace rsz {

class PlacementDensityGrid;
class Resizer;

// Decides where a cell added by optimization goes, and whether an instance may
// grow where it stands, once the design is globally routed: from the routing
// congestion of the GCells involved, judged against the mean congestion
// between the cell's driver and its loads, kept between a floor and a cap,
// and whether the placement has room, as the resizer's placement density grid
// counts it. A location is only snapped to a row origin and the site grid, so
// callers must still legalize.
class BufferSiteFinder
{
 public:
  explicit BufferSiteFinder(Resizer* resizer);

  struct Site
  {
    // Lower-left corner to place the cell at, on a row origin and on the site
    // grid.
    odb::Point location;
    // Whether `location` was already moved to a free site of `region`.
    bool snapped = false;
    // The GCell-sized area `congestion` and `density` describe.
    odb::Rect region;
    // Distance from the requested location, in DBU.
    int displacement = 0;
    float congestion = 0.0f;
    float density = 0.0f;
  };

  // Where a new cell's driver and loads are: the box from the driver to the
  // load nearest it, which bounds where the cell may go, and the box over the
  // driver and all its loads, whose mean congestion sets the ceiling.
  struct DriverLoadBoxes
  {
    odb::Rect nearest;
    odb::Rect span;
  };
  // Nothing without a load.
  static std::optional<DriverLoadBoxes> driverLoadBoxes(
      const odb::Point& driver,
      const std::vector<odb::Point>& loads);

  // Site for `master` asked for at `desired` once globally routed: the
  // emptiest GCell with room for it whose congestion is at most the mean over
  // `boxes`' span, clamped to kMinCeiling and kMaxCeiling, among the one
  // holding `desired` and those within kBoxRadius of it, its own on a tie. Any
  // but its own must reach into `boxes`' nearest box. Without `boxes` the
  // ceiling is kMinCeiling and any GCell in reach may serve. Nothing when none
  // qualifies, and the caller declines the cell.
  std::optional<Site> siteInBox(const odb::Point& desired,
                                odb::dbMaster* master,
                                const std::optional<DriverLoadBoxes>& boxes);

  // `at` in the GCell holding it, judged by nothing: where a buffer planned
  // once globally routed stays when its tree is materialized. No region
  // without the congestion map.
  Site siteAt(const odb::Point& at);

  // Site for a cell `master` that a move adds near `desired`, chosen as
  // rebuffering chooses one: siteInBox() within `boxes`, then snapped to a free
  // site of the GCell that was judged. Nothing when no GCell qualifies, and the
  // move is declined; `desired` with -pnr_aware off.
  std::optional<Site> siteNewCell(const odb::Point& desired,
                                  odb::dbMaster* master,
                                  const std::optional<DriverLoadBoxes>& boxes);
  // Whether siteNewCell() would find a site for `master`, left out of the
  // stats and the debug log: for a policy that screens candidates before they
  // are applied.  Main thread only: it may build the congestion map and the
  // density grid.  True with -pnr_aware off.
  bool newCellAllowed(const odb::Point& desired,
                      odb::dbMaster* master,
                      const std::optional<DriverLoadBoxes>& boxes);

  // Whether `inst` may become `master` where it stands, which it never leaves:
  // its own GCell must be no more congested than the mean between it and its
  // loads, clamped as in siteInBox(), and the GCells within one ring of it
  // must have room for the extra footprint. True with -pnr_aware off.
  bool upsizeFits(odb::dbInst* inst, odb::dbMaster* master);
  // The same verdict, left out of the stats and the debug log: for a policy
  // that screens candidates before they are applied.  Main thread only: it
  // may build the congestion map and the density grid.
  bool upsizeAllowed(odb::dbInst* inst, odb::dbMaster* master);

  // Congestion at a point.  Zero when nothing has been routed yet.
  float congestion(const odb::Point& at);

  // Build the state the siting queries otherwise build on first use (the
  // legalized and routed checks, the row grid, the congestion map, the density
  // grid) so the worker planners do not race to build it. Main thread only,
  // before every batch of worker plans: an edit can make a grid stale.
  void prepareForPlanning();

  // Forget a missing density grid, so the next command looks for it again; the
  // routing layers its GCells are measured from can change between commands.
  // Also forget the rows, which can be rebuilt on the same block.
  void resetGrids();

  // Whether every core instance is on a row origin and the site grid, as after
  // detailed placement.
  bool instancesOnGrid();

  // Placement density of the GCell holding a point, the measure the siting
  // judges by. For reporting where a buffer ended up; zero without the
  // congestion map.
  float gcellDensity(const odb::Point& at);

  // Nearest free spot to `site.location` inside `site.region`, the GCell that
  // was accepted, on the rows and sites; `site.location` snapped there when
  // its footprint is free or nothing in the GCell is. Separates buffers of one
  // tree planned onto the same site without leaving the judged GCell.
  odb::Point freeSiteInRegion(const Site& site, odb::dbMaster* master);

  // Where a `master`-sized cell would stand on free sites of `site.region`:
  // `site.location` snapped there if its footprint is free, else the nearest
  // free spot. Nothing when every site is taken, or without a judged GCell.
  // Leaves the stats and the debug log alone, for a caller choosing between
  // cells; freeSiteInRegion() is the one that places.
  std::optional<odb::Point> findFreeSite(const Site& site,
                                         odb::dbMaster* master);

  // What the siting did, for -pnr_aware debugging.
  struct Stats
  {
    // An acceptable area was found.
    int sited = 0;
    // ... and it was the GCell holding the requested location.
    int kept = 0;
    // Nowhere acceptable: rebuffering declines the candidate.
    int no_site = 0;
    // Cells whose site in the chosen GCell was taken, when a cell is sited
    // or a planned tree is materialized: moved to a free site in the same
    // GCell, or left stacked with the GCell full.
    int unstacked = 0;
    int stacked_full = 0;
    // Upsizes upsizeFits() allowed, and refused for congestion or for room.
    int upsized = 0;
    int upsize_declined_congestion = 0;
    int upsize_declined_room = 0;
    int64_t displacement_sum = 0;
    int displacement_max = 0;
    // The congestion ceilings siteInBox() and upsizeFits() took from the mean
    // between driver and loads, their sum, those the floor or the cap set, and
    // the cells with no loads to take one from.
    int mean_ceilings = 0;
    double mean_ceiling_sum = 0.0;
    int floored = 0;
    int capped = 0;
    int no_loads = 0;
    int upsize_mean_ceilings = 0;
    double upsize_mean_ceiling_sum = 0.0;
    int upsize_floored = 0;
    int upsize_capped = 0;
  };
  // A copy, taken under the lock record() updates the counters under.
  Stats stats() const;
  void resetStats();

 private:
  // upsizeFits() and upsizeAllowed(): `tally` records the stats and logs.
  bool judgeUpsize(odb::dbInst* inst, odb::dbMaster* master, bool tally);
  // Apply `update` to the counters.  The searches also run on rsz's worker
  // planners (RebufferMtGenerator), so every update is serialized here.
  void record(const std::function<void(Stats&)>& update);

  // The row and site grid, read straight from ODB: the density queries say how
  // full an area is, not where a cell may stand.
  struct RowGrid
  {
    bool isValid() const { return !row_y.empty() && site_width > 0; }
    // Row origins, ascending and deduplicated.  A list rather than a pitch, so
    // that fragmented or hybrid rows snap to real rows.
    std::vector<int> row_y;
    int site_width = 0;
    // Shortest row, which is the pitch of a design whose rows are uniform.
    int row_pitch = 0;
    // Span the rows cover in x, so a location is never proposed off them.
    int x_min = 0;
    int x_max = 0;
  };

  // One GCell and its routing congestion.
  struct GCell
  {
    odb::Rect rect;
    float congestion = 0.0f;
  };

  // The resizer's placement density grid, brought up to date. Its bins are the
  // router's GCells, measured from the routing layers' tracks. Nothing without
  // them, which is remembered until resetGrids().
  const PlacementDensityGrid* densityGrid();
  // Nothing until the design is legalized and globally routed; see
  // Resizer::congestionAware().
  grt::RoutingCongestion* routingCongestion() const;
  const RowGrid* rowGrid();
  // The GCells of the congestion map overlapping `region`, least congested
  // first, then nearest `prefer_near`, then by position. None without the map.
  std::vector<GCell> gcellsIn(const odb::Rect& region,
                              const odb::Point& prefer_near);
  // Whether a site can be spoken about at all: PNR-aware optimization on, and
  // the row grid and the density grid in place.
  bool siting(odb::dbMaster* master);

  // Side of a GCell of the congestion map; zero without the map.
  int tileSize();

  // One GCell, with its congestion and density.
  struct HomeCell
  {
    odb::Rect rect;
    float congestion = 0.0f;
    float density = 0.0f;
    // Area standard cells can use in it (see rectFill()).
    double usable = 0.0;
  };

  // The GCell holding `at`, with its congestion and density. Nothing without
  // the congestion map.
  std::optional<HomeCell> gcellAt(const odb::Point& at);

  // The search behind siteInBox(): `desired` when emptiestGCell() picks the
  // GCell holding it, otherwise the free site nearest `desired` in the one it
  // picks. Nothing when none qualifies.
  std::optional<Site> siteEmptiest(const odb::Point& desired,
                                   odb::dbMaster* master,
                                   const std::optional<odb::Rect>& bounds,
                                   float max_congestion);

  // A GCell a cell may go to, the part of it the cell may use, its density,
  // whether it holds the requested location, and its distance from it.
  struct Candidate
  {
    GCell gcell;
    odb::Rect region;
    float density = 0.0f;
    bool home = false;
    int distance = 0;
  };

  // The emptiest GCell with room for `master` and congestion at or under
  // `max_congestion`, among `home` and those within kBoxRadius of it, any but
  // `home` reaching into `bounds`; `home` wins a tie, then the one nearest
  // `desired`. Nothing when none qualifies.
  std::optional<Candidate> emptiestGCell(const HomeCell& home,
                                         const odb::Point& desired,
                                         odb::dbMaster* master,
                                         const std::optional<odb::Rect>& bounds,
                                         float max_congestion);

  // The mean congestion over `span`; nothing without a congestion map.
  std::optional<float> meanCongestion(const odb::Rect& span) const;

  // The congestion a cell between a driver and its loads may not exceed: the
  // mean over `boxes`' span, clamped to kMinCeiling and kMaxCeiling, or
  // kMinCeiling without loads or a congestion map.  `tally` records the stats.
  float siteCeiling(const std::optional<DriverLoadBoxes>& boxes, bool tally);

  // Placement density of a rectangle and the area standard cells can use in it.
  struct RectFill
  {
    float density = 0.0f;
    double usable = 0.0;
  };

  // Placement density of `rect`, unmemoized: its instance area over its usable
  // area, at most 1, and 1 where there is none. Without a density grid the
  // density is zero and all of `rect` is usable.
  RectFill rectFill(const odb::Rect& rect);

  // The share of `usable` area a `master`-sized cell covers. Added to a density
  // taken over the same area so the fit test counts the buffer itself; more
  // than 1 when the cell does not fit.
  static float footprintShare(odb::dbMaster* master, double usable);

  // The area of a `master`-sized cell, 0 for no master.
  static double footprintArea(odb::dbMaster* master);

  // Whether a `master`-sized cell at `at` would stand on placeable rows that
  // nothing else is using.
  bool isFreeSpot(const odb::Point& at, odb::dbMaster* master);

  // Where freeSiteInRegion() starts from: `site.location`, or its snap into
  // `site.region` when it is off the sites.
  odb::Point plannedSite(const Site& site, odb::dbMaster* master);

  // `desired` snapped to a row origin and the site grid, kept inside `bounds`
  // where a `master`-sized cell fits in it, and its origin in them otherwise.
  // Outside them only when they hold no row origin or site.
  odb::Point alignIn(const odb::Rect& bounds,
                     const odb::Point& desired,
                     odb::dbMaster* master);

  // Whether `at` is a row origin on the site grid, with a `master`-sized cell
  // inside the rows.
  bool onSites(const odb::Point& at, odb::dbMaster* master);

  // Nearest aligned spot to `desired` inside `bounds` whose `master`-sized
  // footprint `accept` takes, trying every site within `max_rings` footprints
  // in x and rows in y.
  std::optional<odb::Point> searchSpot(
      const odb::Rect& bounds,
      const odb::Point& desired,
      odb::dbMaster* master,
      int max_rings,
      const std::function<bool(const odb::Rect& footprint)>& accept);

  // A rectangle in microns, for the debug output.
  std::string asMicrons(const odb::Rect& rect) const;

  Resizer* resizer_;
  utl::Logger* logger_;
  Stats stats_;
  mutable std::mutex stats_mutex_;
  // The rows of `row_grid_block_`, read again after resetGrids().
  RowGrid row_grid_;
  odb::dbBlock* row_grid_block_ = nullptr;
  // The block densityGrid() found no density grid for, until resetGrids().
  odb::dbBlock* no_density_block_ = nullptr;
};

}  // namespace rsz
