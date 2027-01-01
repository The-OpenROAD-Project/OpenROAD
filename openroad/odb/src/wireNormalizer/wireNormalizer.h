// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2019-2025, The OpenROAD Authors

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <vector>

#include "odb/db.h"
#include "odb/dbWireCodec.h"
#include "odb/geom.h"

namespace odb {

class ShapeSearch;
struct CandidateSection;

inline constexpr int kMaxCandidateSections = 32;

using CandidateSections = std::array<CandidateSection, kMaxCandidateSections>;

struct WireSection
{
  class Shape
  {
   public:
    Shape(Rect rect,
          dbTechLayer* layer,
          dbTechVia* tech_via,
          dbVia* block_via,
          dbTechNonDefaultRule* rule = nullptr)
        : rect_(rect),
          layer_(layer),
          tech_via_(tech_via),
          block_via_(block_via),
          rule_(rule)
    {
    }

    const Rect& rect() const { return rect_; }
    int xMin() const { return rect_.xMin(); }
    int xMax() const { return rect_.xMax(); }
    int yMin() const { return rect_.yMin(); }
    int yMax() const { return rect_.yMax(); }

    bool isVia() const { return (tech_via_ || block_via_); }
    dbTechVia* getTechVia() const { return tech_via_; }
    dbVia* getVia() const { return block_via_; }
    dbTechLayer* getTechLayer() const { return layer_; }
    dbTechNonDefaultRule* getRule() const { return rule_; }

    void setXmin(int x) { rect_.set_xlo(x); }
    void setXmax(int x) { rect_.set_xhi(x); }
    void setYmin(int y) { rect_.set_ylo(y); }
    void setYmax(int y) { rect_.set_yhi(y); }

   private:
    Rect rect_;
    dbTechLayer* layer_{nullptr};
    dbTechVia* tech_via_{nullptr};
    dbVia* block_via_{nullptr};
    dbTechNonDefaultRule* rule_{nullptr};
  };

  WireSection(const int from_idx,
              const int to_idx,
              const Shape& shape,
              const bool is_vertical,
              const int width,
              const int default_ext)
      : from_idx(from_idx),
        to_idx(to_idx),
        shape(shape),
        is_vertical(is_vertical),
        width(width),
        default_ext(default_ext)
  {
  }

  const int from_idx;  // index to wire_points_
  int to_idx;
  Shape shape;
  const bool is_vertical;
  const int width;
  const int default_ext;
};

struct WirePoint
{
  WirePoint(int x, int y, dbTechLayer* layer) : x(x), y(y), layer(layer) {}

  const int x;
  const int y;

  dbTechLayer* const layer;

  // A short ring is a circular list joining all the points that are
  // shorted to each other, directly or through other shorts.
  WirePoint* next_in_short_ring{nullptr};

  // A point that lies inside a terminal's shape on the same routing level.
  bool is_pin_point{false};

  // Another point connected to a pin point through either
  // a candidate section or a short.
  bool is_connected_to_a_pin_point{false};

  // The next point on the list that carries the state of the two flags above.
  WirePoint* next_for_clear{nullptr};

  int terminal_index{-1};
  WirePoint* next_terminal_point{nullptr};

  // The other end of the candidate section through which this point was
  // bound to its terminal. If another terminal claims this point, or the
  // walk reaches it coming from another terminal, the binding moves there.
  WirePoint* terminal_alternative_point{nullptr};

  int id_on_new_encoding{-1};
};

struct Terminal
{
  Terminal(dbITerm* iterm) : iterm(iterm) {}
  Terminal(dbBTerm* bterm) : bterm(bterm) {}

  void addPoint(WirePoint* point);
  void removePoint(WirePoint* point);

  dbITerm* const iterm{nullptr};
  dbBTerm* const bterm{nullptr};

  WirePoint* pt{nullptr};        // list of points
  WirePoint* first_pt{nullptr};  // first point in dfs

  // Only for bterms: the part of the bpin that sticks out past an overlapping
  // iterm. This is what will actually be used when we search for candidate
  // sections instead of the whole bpin geometry.
  std::optional<Rect> sliced_bpin_box;
};

// A patch of metal the router added at a point of the wire. It takes no
// part in connectivity, so it is carried from the wire as loaded to the
// new encoding as it is.
struct WirePatch
{
  Point origin;
  dbTechLayer* layer;
  Rect offsets;  // of the patch's corners from the origin
  bool written{false};
};

// This is how we keep the information that two sections from different paths
// are touching each other: two points, one from each section. Each point is
// the end of the section that is closest to where the two touch.
// Usually, the two points are the same spot, but not necessarily.
struct Short
{
  Short(int i0, int i1) : i0(i0), i1(i1) {}

  const int i0;
  const int i1;
  bool skip{false};
};

class ConnectionGraph;

// A wire section whose geometry is touching a terminal's shape, so it
// is considered a candidate to possess the wire point that represents
// the connection of the wire with that terminal.
struct CandidateSection
{
  int index;
  int routing_level;  // From the database.
  Rect terminal_box;
};

struct EncodedWireResult
{
  std::vector<int> data;
  std::vector<unsigned char> opcodes;
  bool has_wire_points{false};
  bool has_special_wires{false};
  bool has_terminals{false};
};

class WireNormalizer
{
 public:
  WireNormalizer(utl::Logger* logger);
  ~WireNormalizer();

  void normalizeWireConnectivity();
  void prepareWireConnectivity(EncodedWireResult& out);
  static void commitWireConnectivity(dbNet* net, const EncodedWireResult& in);
  void setNet(dbNet* net);

  const WirePoint& wirePoint(int point_index) const;
  int distance(int fr, int to) const;

 private:
  // Sections and points dropped while merging runs, and the live sections
  // meeting at each point.
  struct MergeState
  {
    std::vector<std::vector<int>> point_sections;
    std::vector<bool> removed_points;
    std::vector<bool> removed_sections;
    bool merged{false};
  };

  void clear();
  void setManufacturingGrid();
  void loadTerminals();
  void loadWire();
  // Collects the patches of the wire, ordered by origin.
  void loadPatches(dbWire* wire);
  void loadSWire(dbNet* net);

  WirePoint& wirePoint(int point_index);

  void splitTtop();
  void splitBySj(int j, int rt, int sjxMin, int sjyMin, int sjxMax, int sjyMax);
  void mergeCollinearSectionsInsidePins();
  void mergeSectionsAt(int point_index, MergeState& state);
  void removeMergedSectionsAndPoints(const MergeState& state);
  void splitSectionsForTerminalConnection();
  std::optional<Point> findSplitPoint(const CandidateSection& candidate) const;
  int computeSnappedCenter(int min, int max) const;
  void splitWireSection(int section_index, const Point& at);
  void populateShapeSearch();
  void identifyShorts();
  void removeShortLoops();
  void removeWireLoops();
  void identifyCandidateSections();
  void identifyCandidateSections(int terminal_index);
  void identifyTerminalWirePoints();
  void writeNewEncoding(bool no_convert, bool defer_commit = false);
  bool checkConnected();
  WirePoint* addWirePoint(int x, int y, dbTechLayer* layer);
  void addWireSection(const dbShape& s,
                      int from_idx,
                      int to_idx,
                      dbTechNonDefaultRule* rule = nullptr);
  void addWireSection(int k,
                      const WireSection::Shape& s,
                      int from_idx,
                      int to_idx,
                      int xmin,
                      int ymin,
                      int xmax,
                      int ymax);
  void addITerm(dbITerm* iterm);
  void addBTerm(dbBTerm* bterm);
  void connectShapes(int j, int k);
  bool terminalContainsWirePoint(int terminal_index) const;
  void connectTerm(int terminal_index, bool soft);
  void connectTermSoft(int terminal_index, int rt, const Rect& rect, int k);
  void addShort(int i0, int i1);
  void setSring();
  void sliceBPinsOverlappingITerms();

  int getStartNode();
  void findDriver(dbITerm** iterm, dbBTerm** bterm);
  void addToWire(int fr, int to, int k, bool is_short, bool is_loop);
  int getExtension(int ipt, const WireSection* wire_section);
  int addPoint(int ipt, const WireSection* wire_section);
  int addPoint(int from_idx, int ipt, const WireSection* wire_section);
  // Writes the point again with the extension that the section has there,
  // where the encoding has another one in force for a segment that
  // continues the path. A path that cannot take the repeated point, having
  // neither a segment nor a via yet, gets a branch from the point instead.
  void addPointIfExtChanges(int ipt, const WireSection* wire_section);
  int getDisconnectedStart();
  void copyWireIdToVisitedShorts(int j);
  // Writes the patches whose origin is the wire point `ipt`, which must be
  // the point the encoder is at.
  void writePatchesAt(int ipt);
  // Moves the origin of each patch that is not at an end of a wire section
  // on its layer to the nearest such end, so that every patch follows a
  // point of the new encoding.
  void anchorPatches();
  // Returns the index of the end of a wire section on `layer` nearest to
  // `box`, or -1 where no section has an end on the layer.
  int nearestSectionEnd(const Rect& box, const dbTechLayer* layer) const;
  void checkPatchesWritten() const;

  utl::Logger* logger_{nullptr};

  std::unique_ptr<ShapeSearch> shape_search_;
  std::unique_ptr<ConnectionGraph> connection_graph_;

  dbNet* net_{nullptr};
  bool has_special_wires_{false};
  int manufacturing_grid_{0};

  // The description of the wire.
  std::vector<WireSection> wire_sections_;
  std::vector<WirePoint> wire_points_;
  std::vector<Terminal> terminals_;
  std::vector<Short> shorts_;
  std::vector<WirePatch> patches_;  // ordered by origin

  // Used for determining the wire points that represent the connection
  // with terminals.
  std::vector<CandidateSections> candidate_sections_;
  std::vector<int> candidate_section_count_;
  WirePoint* first_for_clear_{nullptr};

  // Graph walk and writing of the new wire encoding.
  // Note that the restart terminals are also used in the section above,
  // during the connectivity check between the hard and soft passes.
  std::vector<Terminal*> restart_terminals_;
  int last_id_{-1};
  dbTechNonDefaultRule* net_rule_{nullptr};
  dbTechNonDefaultRule* path_rule_{nullptr};
  bool need_short_wire_id_{false};
  // The extension written at the last point of the path, which the segment
  // that continues from it also gets; none where the point has the default
  // extension, and none after a via.
  std::optional<int> path_ext_;
  dbWireEncoder encoder_;
  dbWire* new_wire_{nullptr};
};

}  // namespace odb
