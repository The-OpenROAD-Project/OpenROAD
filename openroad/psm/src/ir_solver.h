// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2024-2025, The OpenROAD Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "Eigen/Sparse"
#include "boost/geometry/geometry.hpp"
#include "boost/polygon/polygon.hpp"
#include "connection.h"
#include "debug_gui.h"
#include "ir_network.h"
#include "node.h"
#include "odb/PtrSetMap.h"
#include "odb/db.h"
#include "odb/dbTransform.h"
#include "odb/geom.h"
#include "psm/pdnsim.h"
#include "utl/Logger.h"

namespace sta {
class dbSta;
class Scene;
}  // namespace sta

namespace est {
class EstimateParasitics;
}

namespace psm {
class IRNetwork;
class IRShort;

// The conductance matrix uses 64-bit storage indices.  With the default
// 32-bit int, the workspace sizing in Eigen::SparseLU's default COLAMD
// ordering (2 * nnz + ... evaluated in StorageIndex arithmetic) overflows
// on very large power grids (roughly 90M+ nodes) and segfaults, even
// though the matrix itself is still below the 32-bit nnz limit.
using ConductanceMatrix = Eigen::
    SparseMatrix<Connection::Conductance, Eigen::ColMajor, std::int64_t>;

class IRSolver
{
 public:
  using Voltage = double;
  using Current = double;
  using Power = float;

  struct Results
  {
    Voltage net_voltage = 0.0;
    Voltage worst_voltage = 0.0;
    Voltage worst_ir_drop = 0.0;
    Voltage avg_voltage = 0.0;
    Voltage avg_ir_drop = 0.0;
    float max_percent = 0.0;
    Power total_power = 0.0;
  };
  struct EMResults
  {
    Current max_current = 0.0;
    Current avg_current = 0.0;
    std::size_t resistors = 0;
  };
  struct ConnectivityResults
  {
    std::set<Node*, Node::Compare> unconnected_nodes;
    std::set<ITermNode*, Node::Compare> unconnected_iterms;
  };

  using UserVoltages = odb::PtrMap<odb::dbNet, std::map<sta::Scene*, Voltage>>;
  using UserPowers = odb::PtrMap<odb::dbInst, std::map<sta::Scene*, Power>>;

  IRSolver(odb::dbNet* net,
           bool floorplanning,
           sta::dbSta* sta,
           est::EstimateParasitics* estimate_parasitics,
           utl::Logger* logger,
           const UserVoltages& user_voltages,
           const UserPowers& user_powers,
           const PDNSim::GeneratedSourceSettings& generated_source_settings);
  IRSolver(std::unique_ptr<IRNetwork> network,
           sta::dbSta* sta,
           est::EstimateParasitics* estimate_parasitics,
           utl::Logger* logger,
           const UserVoltages& user_voltages,
           const UserPowers& user_powers,
           const PDNSim::GeneratedSourceSettings& generated_source_settings);
  // Defined in the source file, since the shorts are only forward declared
  ~IRSolver();

  odb::dbNet* getNet() const { return net_; };

  bool check(bool check_bterms,
             bool check_placed,
             const odb::dbTransform& marker_transform = {});

  void solve(sta::Scene* corner,
             GeneratedSourceType source_type,
             const std::string& source_file);

  void report(sta::Scene* corner) const;
  void reportEM(sta::Scene* corner) const;

  Results getSolution(sta::Scene* corner) const;
  EMResults getEMSolution(sta::Scene* corner) const;
  PDNSim::IRDropByPoint getIRDrop(odb::dbTechLayer* layer,
                                  sta::Scene* corner) const;
  ConnectivityResults getConnectivityResults() const;

  void enableGui(bool enable);

  void writeErrorFile(const std::string& error_file) const;
  void writeErrorFile(std::ofstream& report) const;
  void writeInstanceVoltageFile(const std::string& voltage_file,
                                sta::Scene* corner) const;
  void writeEMFile(const std::string& em_file, sta::Scene* corner) const;
  void writeSpiceFile(GeneratedSourceType source_type,
                      const std::string& spice_file,
                      sta::Scene* corner,
                      const std::string& voltage_source_file) const;

  bool belongsTo(Node* node) const;
  bool belongsTo(Connection* connection) const;

  std::vector<sta::Scene*> getCorners() const;
  bool hasSolution(sta::Scene* corner) const;
  // Report that no solve has produced data for this corner, and stop, so a
  // report derived from one fails with a usable message instead of an
  // out-of-range map lookup. Each writer tests the map it actually reads
  // rather than hasSolution(): a grid solved with no powered instances has
  // voltages and an empty current map, and voltages are still reportable.
  void reportNoSolution(sta::Scene* corner) const;
  Voltage getNetVoltage(sta::Scene* corner) const;
  std::optional<Voltage> getVoltage(sta::Scene* corner, Node* node) const;

  std::optional<Voltage> getSDCVoltage(sta::Scene* corner,
                                       odb::dbNet* net) const;
  std::optional<Voltage> getPVTVoltage(sta::Scene* corner) const;
  std::optional<Voltage> getUserVoltage(sta::Scene* corner,
                                        odb::dbNet* net) const;
  std::optional<Voltage> getSolutionVoltage(sta::Scene* corner) const;
  void clearSolution(sta::Scene* corner);

  odb::dbNet* getPowerNet() const;

  Connection::ResistanceMap getResistanceMap(sta::Scene* corner) const;
  void assertResistanceMap(sta::Scene* corner) const;

  IRNetwork* getNetwork() const { return network_.get(); }

 private:
  struct AssemblyData;

  template <typename T>
  using ValueNodeMap = std::map<const Node*, T>;
  using LayerPolygons
      = odb::PtrMap<odb::dbTechLayer, std::vector<odb::Polygon>>;

  // The metal one instance pin of the net holds on a layer
  struct InstPinShape
  {
    odb::dbInst* inst;
    odb::Polygon polygon;
  };
  using InstPinTree
      = boost::geometry::index::rtree<std::pair<odb::Rect, InstPinShape>,
                                      boost::geometry::index::quadratic<16>>;

  odb::dbBlock* getBlock() const;
  odb::dbTech* getTech() const;

  bool checkOpen();
  bool checkBTerms() const;
  bool checkShort(bool check_placed);
  // Walks every object that could short the net. Returns false when the
  // walk stopped early because the entry limit was reached, so the shorts
  // it collected are only part of what the design holds.
  bool findShorts(bool check_placed);
  // Adds one short to the list. Returns false when the list is already at
  // the entry limit and the short was not added.
  bool addShort(std::unique_ptr<IRShort> short_entry);
  // Checks one object against the net. Each returns false when the entry
  // limit was reached, so the caller stops walking.
  bool checkShortBPinBox(odb::dbBPin* bpin, odb::dbBox* box);
  bool checkShortNetBox(odb::dbNet* net, odb::dbBox* box);
  bool checkShortNetShape(odb::dbNet* net, const odb::dbShape& shape);
  // The obstructions of a master, clipped to the cell and with the pins of
  // the master removed from them.
  LayerPolygons getMasterObstructions(odb::dbMaster* master) const;
  LayerPolygons getMasterTerms(odb::dbMTerm* mterm) const;
  // The pins of the net on each routing layer, for removeAbuttedPins. Holds
  // the instances the check looks at, only the fixed ones unless
  // check_placed.
  odb::PtrMap<odb::dbTechLayer, InstPinTree> buildInstPinTrees(
      bool check_placed) const;
  // Takes the metal that is on the net out of an overlap between an
  // obstruction of the instance and the net. An obstruction has no net, but
  // a rail drawn as one is on the net when the instance's own pin of the net
  // covers it on the next routing layer and it abuts into the pin of another
  // instance.
  std::vector<odb::Polygon> removeAbuttedPins(odb::dbInst* inst,
                                              odb::dbTechLayer* layer,
                                              const odb::Polygon& overlap,
                                              bool check_placed);
  std::vector<odb::Polygon> determineShortShapes(odb::dbTechLayer* layer,
                                                 const odb::Polygon& polygon,
                                                 bool require_overlap
                                                 = false) const;
  std::vector<odb::Polygon> determineShortShapes(odb::dbTechLayer* layer,
                                                 const odb::Rect& rect) const;
  // The shape tree of a layer, or null when the net has no shape on it.
  // The trees are built once by checkShort, building one is linear in the
  // shapes of the layer so it cannot be done per object checked against it.
  const IRNetwork::ShapeTree* getShortCheckTree(odb::dbTechLayer* layer) const;

  odb::PtrMap<odb::dbInst, Power> getInstancePower(sta::Scene* corner) const;
  Voltage getPowerNetVoltage(sta::Scene* corner) const;

  std::vector<std::pair<Connection*, Current>> generateCurrentMap(
      sta::Scene* corner) const;
  std::vector<Node*> getReportNodes() const;
  std::string getAnalysisNetName() const;

  Connection::ConnectionMap<Connection::Conductance> generateConductanceMap(
      sta::Scene* corner,
      const Connections& connections) const;
  Voltage generateSourceNodes(GeneratedSourceType source_type,
                              const std::string& source_file,
                              sta::Scene* corner,
                              SourceNodes& sources) const;
  SourceNodes generateSourceNodesFromBTerms() const;
  SourceNodes generateSourceNodesGenericFull() const;
  SourceNodes generateSourceNodesGenericStraps() const;
  SourceNodes generateSourceNodesGenericBumps() const;
  SourceNodes generateSourceNodesFromShapes(
      const std::set<odb::Rect>& shapes) const;
  SourceNodes generateSourceNodesFromShapes(
      IRNetwork* network,
      const std::set<odb::Rect>& shapes) const;
  Voltage generateSourceNodesFromSourceFile(const std::string& source_file,
                                            sta::Scene* corner,
                                            SourceNodes& sources) const;

  void reportUnconnectedNodes(const odb::dbTransform& marker_transform) const;
  void reportMissingBTerm() const;
  void reportShortedNodes(const odb::dbTransform& marker_transform) const;

  std::map<Node*, Connection::ConnectionSet> getNodeConnectionMap(
      const Connection::ConnectionMap<Connection::Conductance>& conductance)
      const;
  IRSolver::Power buildNodeCurrentMap(sta::Scene* corner,
                                      ValueNodeMap<Current>& currents) const;
  std::map<Node*, std::size_t> assignNodeIDs(const Node::NodeSet& nodes,
                                             std::size_t start = 0) const;
  std::map<Node*, std::size_t> assignNodeIDs(const SourceNodes& nodes,
                                             std::size_t start = 0) const;
  void buildCondMatrixAndVoltages(
      bool is_ground,
      const std::map<Node*, Connection::ConnectionSet>& node_connections,
      const ValueNodeMap<Current>& currents,
      const Connection::ConnectionMap<Connection::Conductance>& conductance,
      const std::map<Node*, std::size_t>& node_index,
      ConductanceMatrix& g_matrix,
      Eigen::VectorXd& j_vector) const;
  void addSourcesToMatrixAndVoltages(
      Voltage src_voltage,
      const SourceNodes& sources,
      const std::map<Node*, std::size_t>& node_index,
      ConductanceMatrix& g_matrix,
      Eigen::VectorXd& j_vector) const;

  void addAssemblyLoads(odb::dbNet* net,
                        const odb::PtrMap<odb::dbInst, Power>& powers,
                        Voltage power_voltage);
  std::string getMetricKey(const std::string& key, sta::Scene* corner) const;

  void dumpVector(const Eigen::VectorXd& vector, const std::string& name) const;
  void dumpMatrix(const ConductanceMatrix& matrix,
                  const std::string& name) const;
  void dumpConductance(
      const Connection::ConnectionMap<Connection::Conductance>& cond,
      const std::string& name) const;

  void addAssemblyVoltageSourcesFromFile(const std::string& source_file);
  bool buildSourceMap(std::map<std::size_t, Voltage>& sources) const;
  Voltage getNominalVoltage(sta::Scene* corner, odb::dbNet* net) const;
  void solveAssembly(sta::Scene* corner, const std::string& source_file);

  odb::dbNet* net_;

  utl::Logger* logger_;
  est::EstimateParasitics* estimate_parasitics_;
  sta::dbSta* sta_;

  std::unique_ptr<IRNetwork> network_;
  std::unique_ptr<AssemblyData> assembly_;

  std::unique_ptr<DebugGui> gui_;

  const UserVoltages& user_voltages_;
  const UserPowers& user_powers_;
  std::map<sta::Scene*, Voltage> solution_voltages_;
  std::map<sta::Scene*, Power> solution_power_;

  const PDNSim::GeneratedSourceSettings& generated_source_settings_;

  std::optional<bool> connected_;

  std::map<sta::Scene*, ValueNodeMap<Voltage>> voltages_;
  std::map<sta::Scene*, ValueNodeMap<Current>> currents_;

  std::vector<std::unique_ptr<IRShort>> shorts_;
  odb::PtrMap<odb::dbTechLayer, IRNetwork::ShapeTree> short_check_trees_;
  // Built by the first obstruction that overlaps the net, most designs have
  // none
  std::optional<odb::PtrMap<odb::dbTechLayer, InstPinTree>> inst_pin_trees_;

  static constexpr Current kSpiceFileMinCurrent = 1e-18;
  static constexpr size_t kMaxShortEntries = 10000;
  static constexpr const char* kMarkerCategory = "PSM";
};

}  // namespace psm
