// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "odb/dbTypes.h"
#include "rcx/extRCap.h"
#include "rcx/extSpef.h"
#include "utl/Logger.h"

namespace rcx {

namespace {

class ScopedTempFile
{
 public:
  explicit ScopedTempFile(std::string_view prefix)
  {
    static std::atomic<uint64_t> counter{0};
    const auto dir = std::filesystem::path(::testing::TempDir());
    path_
        = (dir
           / (std::string(prefix) + "_" + std::to_string(counter++) + ".spef"))
              .string();
  }

  ~ScopedTempFile() { std::remove(path_.c_str()); }

  ScopedTempFile(const ScopedTempFile&) = delete;
  ScopedTempFile& operator=(const ScopedTempFile&) = delete;

  const std::string& path() const { return path_; }

  void write(std::string_view contents) const
  {
    std::ofstream out(path_);
    ASSERT_TRUE(out.is_open());
    out << contents;
    out.close();
  }

  std::string read() const
  {
    std::ifstream in(path_);
    EXPECT_TRUE(in.is_open());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  }

 private:
  std::string path_;
};

struct DbDeleter
{
  void operator()(odb::dbDatabase* db) const
  {
    if (db != nullptr) {
      odb::dbDatabase::destroy(db);
    }
  }
};

using UniqueDb = std::unique_ptr<odb::dbDatabase, DbDeleter>;

class SpefTestFixture : public ::testing::Test
{
 protected:
  void SetUp() override
  {
    db_.reset(odb::dbDatabase::create());
    db_->setLogger(&logger_);
    db_->setDbuPerMicron(1000);
    tech_ = odb::dbTech::create(db_.get(), "tech");
    met1_ = odb::dbTechLayer::create(
        tech_, "met1", odb::dbTechLayerType::ROUTING);
    lib_ = odb::dbLib::create(db_.get(), "lib", tech_, '/');
    chip_ = odb::dbChip::create(db_.get(), tech_, "top");
    block_ = odb::dbBlock::create(chip_, "top");
    block_->setDefUnits(1000);
    block_->setDieArea(odb::Rect(0, 0, 20000, 20000));
    block_->setCornerCount(1);
    block_->getExtControl()->_foreign = true;

    master_ = makeBufferMaster("BUF_ESC", "A.0", "Y:1");
  }

  odb::dbMaster* makeBufferMaster(const char* name,
                                  const char* in_pin,
                                  const char* out_pin)
  {
    odb::dbMaster* master = odb::dbMaster::create(lib_, name);
    master->setWidth(1000);
    master->setHeight(1000);

    odb::dbMTerm* in_mterm
        = odb::dbMTerm::create(master, in_pin, odb::dbIoType::INPUT);
    odb::dbMPin* in_mpin = odb::dbMPin::create(in_mterm);
    odb::dbBox::create(in_mpin, met1_, 0, 0, 100, 100);

    odb::dbMTerm* out_mterm
        = odb::dbMTerm::create(master, out_pin, odb::dbIoType::OUTPUT);
    odb::dbMPin* out_mpin = odb::dbMPin::create(out_mterm);
    odb::dbBox::create(out_mpin, met1_, 900, 0, 1000, 100);

    master->setFrozen();
    return master;
  }

  odb::dbInst* makePlacedInst(const char* name,
                              odb::dbMaster* master,
                              const int x,
                              const int y)
  {
    odb::dbInst* inst = odb::dbInst::create(block_, master, name);
    inst->setOrigin(x, y);
    inst->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    return inst;
  }

  odb::dbBTerm* makePlacedBTerm(odb::dbNet* net,
                                const char* name,
                                const odb::dbIoType io_type,
                                const int x,
                                const int y)
  {
    odb::dbBTerm* bterm = odb::dbBTerm::create(net, name);
    bterm->setIoType(io_type);
    odb::dbBPin* bpin = odb::dbBPin::create(bterm);
    bpin->setPlacementStatus(odb::dbPlacementStatus::PLACED);
    odb::dbBox::create(bpin, met1_, x, y, x + 100, y + 100);
    return bterm;
  }

  odb::dbCapNode* makeITermCapNode(odb::dbNet* net,
                                   odb::dbITerm* iterm,
                                   const double cap_ff)
  {
    odb::dbCapNode* node = odb::dbCapNode::create(net, 0, true);
    node->setITermFlag();
    node->setNode(iterm->getId());
    iterm->setExtId(node->getId());
    node->setCapacitance(cap_ff, 0);
    return node;
  }

  odb::dbCapNode* makeBTermCapNode(odb::dbNet* net,
                                   odb::dbBTerm* bterm,
                                   const double cap_ff)
  {
    odb::dbCapNode* node = odb::dbCapNode::create(net, 0, true);
    node->setBTermFlag();
    node->setNode(bterm->getId());
    bterm->setExtId(node->getId());
    node->setCapacitance(cap_ff, 0);
    return node;
  }

  odb::dbCapNode* makeInternalCapNode(odb::dbNet* net,
                                      const uint32_t node_num,
                                      const double cap_ff)
  {
    odb::dbCapNode* node = odb::dbCapNode::create(net, 0, true);
    node->setInternalFlag();
    node->setNode(node_num);
    node->setCapacitance(cap_ff, 0);
    return node;
  }

  // Build valid dbRSeg chain where getZeroRSeg() is the head pointing to
  // the real segments (dbRSeg::create prepends to the net's r_segs_ list).
  void buildRSegChain(
      odb::dbNet* net,
      odb::dbCapNode* driver_node,
      const std::vector<std::pair<odb::dbCapNode*, odb::dbCapNode*>>& edges,
      const std::vector<double>& resistances)
  {
    for (size_t i = edges.size(); i > 0; --i) {
      const size_t idx = i - 1;
      odb::dbRSeg* rseg = odb::dbRSeg::create(net, 0, 0, 0, true);
      rseg->setSourceNode(edges[idx].first->getId());
      rseg->setTargetNode(edges[idx].second->getId());
      rseg->setResistance(resistances[idx], 0);
    }
    int x = 0;
    int y = 0;
    driver_node->getTermCoords(x, y, block_);
    odb::dbRSeg* zrseg = odb::dbRSeg::create(net, x, y, 0, true);
    zrseg->setTargetNode(driver_node->getId());
  }

  double sumNetResistance(odb::dbNet* net) const
  {
    double total = 0.0;
    for (odb::dbRSeg* rseg : net->getRSegs()) {
      total += rseg->getResistance(0);
    }
    return total;
  }

  double sumNetGroundCap(odb::dbNet* net) const
  {
    double total = 0.0;
    for (odb::dbCapNode* node : net->getCapNodes()) {
      total += node->getCapacitance(0);
    }
    return total;
  }

  uint32_t readSpefFile(const std::string& path,
                        const char* node_coord = nullptr,
                        const bool m_map = false,
                        bool* rseg_coord_out = nullptr)
  {
    extSpef reader(tech_, block_, &logger_, "", nullptr);
    reader.incr_rRun();
    reader.setCornerCnt(1);
    EXPECT_TRUE(reader.setInSpef(path.c_str()));
    bool rseg_coord = false;
    const uint32_t count = reader.readBlock(
        /*debug=*/0,
        /*tnets=*/{},
        /*force=*/true,
        /*rConn=*/true,
        /*nodeCoord=*/node_coord,
        /*rCap=*/true,
        /*rOnlyCCcap=*/false,
        /*rRes=*/true,
        /*cc_thres=*/-1.0f,
        /*length_unit=*/1.0f,
        /*extracted=*/false,
        /*keepLoadedCorner=*/false,
        /*stampWire=*/false,
        /*testParsing=*/0,
        /*app_print_limit=*/0,
        /*m_map=*/m_map,
        /*corner=*/0,
        /*low=*/0.0,
        /*up=*/0.0,
        /*excludeNetSubWord=*/nullptr,
        /*netSubWord=*/nullptr,
        /*capStatsFile=*/nullptr,
        /*dbCornerName=*/nullptr,
        /*calibrateBaseCorner=*/nullptr,
        /*spefCorner=*/-1,
        /*fixLoop=*/0,
        rseg_coord);
    block_->getExtControl()->_foreign = true;
    if (rseg_coord_out != nullptr) {
      *rseg_coord_out = rseg_coord;
    }
    return count;
  }

  utl::Logger logger_;
  UniqueDb db_;
  odb::dbTech* tech_ = nullptr;
  odb::dbTechLayer* met1_ = nullptr;
  odb::dbLib* lib_ = nullptr;
  odb::dbChip* chip_ = nullptr;
  odb::dbBlock* block_ = nullptr;
  odb::dbMaster* master_ = nullptr;
};

TEST(ExtSpefUnescapeTest, UnescapeName)
{
  EXPECT_EQ(extSpef::unescapeName(""), "");
  EXPECT_EQ(extSpef::unescapeName("plain_net"), "plain_net");

  EXPECT_EQ(extSpef::unescapeName(R"(a\.b\$c\[0\]\/d\:e)"), "a.b$c[0]/d:e");
  EXPECT_EQ(extSpef::unescapeName(R"(\.\$)"), ".$");

  // Preserve OpenDB escapes when keep_escaped contains them.
  constexpr std::string_view kGcdNet = R"(dpath\.a_lt_b\$in0\[13\])";
  EXPECT_EQ(extSpef::unescapeName(kGcdNet, R"(/[]\)"),
            R"(dpath.a_lt_b$in0\[13\])");
  EXPECT_EQ(extSpef::unescapeName(kGcdNet, "/"), "dpath.a_lt_b$in0[13]");
  EXPECT_EQ(extSpef::unescapeName(kGcdNet, ""), "dpath.a_lt_b$in0[13]");

  constexpr std::string_view kMixedInst = R"(b/disolved_block\/leaf\$1\[0\])";
  EXPECT_EQ(extSpef::unescapeName(kMixedInst, R"(/[]\)"),
            R"(b/disolved_block\/leaf$1\[0\])");
  EXPECT_EQ(extSpef::unescapeName(kMixedInst, "/"),
            R"(b/disolved_block\/leaf$1[0])");
  EXPECT_EQ(extSpef::unescapeName(kMixedInst, ""),
            "b/disolved_block/leaf$1[0]");

  // Double backslash and trailing lone backslash.
  EXPECT_EQ(extSpef::unescapeName(R"(a\\b)", R"(/[]\)"), R"(a\\b)");
  EXPECT_EQ(extSpef::unescapeName(R"(a\\b)", "/"), R"(a\b)");
  EXPECT_EQ(extSpef::unescapeName(R"(a\\b)", ""), R"(a\b)");
  EXPECT_EQ(extSpef::unescapeName(R"(trail\)"), R"(trail\)");
  EXPECT_EQ(extSpef::unescapeName(R"(\)"), R"(\)");
}

TEST(ExtSpefUnescapeTest, ReplaceDivider)
{
  EXPECT_EQ(extSpef::replaceDivider("a|b|c", '|', '/'), "a/b/c");
  EXPECT_EQ(extSpef::replaceDivider(R"(a|u\|pipe|sig\.0)", '|', '/'),
            R"(a/u\|pipe/sig\.0)");
  EXPECT_EQ(extSpef::replaceDivider(R"(a\\|b)", '|', '/'), R"(a\\/b)");
  EXPECT_EQ(extSpef::replaceDivider(R"(a|b\/c)", '|', '/'), R"(a/b\/c)");
  EXPECT_EQ(extSpef::replaceDivider(R"(a|trail\)", '|', '/'), R"(a/trail\)");
}

TEST(ExtSpefUnescapeTest, FindUnescapedDelimiter)
{
  EXPECT_EQ(extSpef::findUnescapedDelimiter("inst:pin", ':'), 4u);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(port\:out)", ':'), std::nullopt);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(port\:0)", ':'), std::nullopt);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(u\:0:A)", ':'), 4u);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(net\:0:1)", ':'), 6u);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(*5:Y\:1)", ':'), 2u);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(u\\:A)", ':'), 3u);
  EXPECT_EQ(extSpef::findUnescapedDelimiter(R"(port\)", ':'), std::nullopt);
}

TEST_F(SpefTestFixture, WriteAndReadRoundTripWithEscapedNames)
{
  odb::dbNet* net_gcd = odb::dbNet::create(block_, R"(dpath.a_lt_b$in0\[13\])");
  odb::dbNet* net_bus = odb::dbNet::create(block_, "sub/sig.net$1[2]");
  odb::dbNet* net_colon = odb::dbNet::create(block_, "net:colon");

  odb::dbBTerm* port_in
      = makePlacedBTerm(net_gcd, "port.in$0[1]", odb::dbIoType::INPUT, 0, 0);
  odb::dbBTerm* port_out
      = makePlacedBTerm(net_colon, "port:out", odb::dbIoType::OUTPUT, 8000, 0);

  odb::dbInst* inst_ctrl = makePlacedInst("u_ctrl.reg$0[3]", master_, 1000, 0);
  odb::dbInst* inst_slash
      = makePlacedInst(R"(disolved_top\/leaf)", master_, 3000, 0);
  odb::dbInst* inst_mixed
      = makePlacedInst(R"(b/disolved_block\/leaf$1[0])", master_, 5000, 0);
  odb::dbInst* inst_colon = makePlacedInst("u:colon", master_, 7000, 0);

  inst_ctrl->findITerm("A.0")->connect(net_gcd);
  inst_slash->findITerm("A.0")->connect(net_gcd);
  inst_ctrl->findITerm("Y:1")->connect(net_bus);
  inst_mixed->findITerm("A.0")->connect(net_bus);
  inst_colon->findITerm("A.0")->connect(net_bus);
  inst_colon->findITerm("Y:1")->connect(net_colon);

  // Parasitics for net_gcd.
  odb::dbCapNode* gcd_src = makeBTermCapNode(net_gcd, port_in, 1.5);
  odb::dbCapNode* gcd_n1
      = makeITermCapNode(net_gcd, inst_ctrl->findITerm("A.0"), 2.0);
  odb::dbCapNode* gcd_n2
      = makeITermCapNode(net_gcd, inst_slash->findITerm("A.0"), 2.5);
  buildRSegChain(
      net_gcd, gcd_src, {{gcd_src, gcd_n1}, {gcd_n1, gcd_n2}}, {10.0, 15.0});

  // Parasitics for net_bus.
  odb::dbCapNode* bus_src
      = makeITermCapNode(net_bus, inst_ctrl->findITerm("Y:1"), 3.0);
  odb::dbCapNode* bus_mid = makeInternalCapNode(net_bus, 1, 1.25);
  odb::dbCapNode* bus_n1
      = makeITermCapNode(net_bus, inst_mixed->findITerm("A.0"), 1.75);
  odb::dbCapNode* bus_n2
      = makeITermCapNode(net_bus, inst_colon->findITerm("A.0"), 2.25);
  buildRSegChain(net_bus,
                 bus_src,
                 {{bus_src, bus_mid}, {bus_mid, bus_n1}, {bus_mid, bus_n2}},
                 {8.0, 12.0, 14.0});

  // Parasitics for net_colon (includes internal node and coupling cap).
  odb::dbCapNode* col_src
      = makeITermCapNode(net_colon, inst_colon->findITerm("Y:1"), 4.0);
  odb::dbCapNode* col_mid = makeInternalCapNode(net_colon, 1, 1.5);
  odb::dbCapNode* col_dst = makeBTermCapNode(net_colon, port_out, 2.5);
  buildRSegChain(
      net_colon, col_src, {{col_src, col_mid}, {col_mid, col_dst}}, {5.0, 7.0});

  odb::dbCCSeg* cc = odb::dbCCSeg::create(bus_mid, col_mid, true);
  cc->setCapacitance(0.75, 0);

  ScopedTempFile spef_file("rcx_roundtrip");
  {
    extSpef writer(tech_, block_, &logger_, "1.0", nullptr);
    writer._writeNameMap = true;
    writer.preserveFlag(true);
    writer.setCornerCnt(1);
    ASSERT_GE(writer.getWriteCorner(-1, nullptr), -1);
    writer.setDesign(block_->getName().c_str());
    ASSERT_TRUE(writer.setOutSpef(spef_file.path().c_str()));
    writer.writeBlock("",
                      "PF",
                      "OHM",
                      /*stopAfterNameMap=*/false,
                      /*tnets=*/{},
                      /*wClock=*/false,
                      /*wConn=*/true,
                      /*wCap=*/true,
                      /*wOnlyCCcap=*/false,
                      /*wRes=*/true,
                      /*noCnum=*/false,
                      /*stopBeforeDnets=*/false,
                      /*noBackSlash=*/false,
                      /*parallel=*/false);
  }

  // Verify the writer actually emitted escaped SPEF names so the round-trip
  // genuinely exercises #12593.
  const std::string spef_text = spef_file.read();
  EXPECT_NE(spef_text.find("*NAME_MAP"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(dpath\.a_lt_b\$in0\[13\])"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(sub/sig\.net\$1[2])"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(net\:colon)"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(u_ctrl\.reg\$0\[3\])"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(disolved_top\/leaf)"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(b/disolved_block\/leaf\$1\[0\])"),
            std::string::npos);
  EXPECT_NE(spef_text.find(R"(u\:colon)"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(A\.0)"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(Y\:1)"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(port\.in\$0[1])"), std::string::npos);
  EXPECT_NE(spef_text.find(R"(port\:out)"), std::string::npos);

  net_gcd->destroyParasitics();
  net_bus->destroyParasitics();
  net_colon->destroyParasitics();

  const uint32_t nets_read = readSpefFile(spef_file.path());
  EXPECT_EQ(nets_read, 3u);

  EXPECT_TRUE(net_gcd->isSpef());
  EXPECT_TRUE(net_bus->isSpef());
  EXPECT_TRUE(net_colon->isSpef());

  EXPECT_NEAR(sumNetGroundCap(net_gcd), 6.0, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_gcd), 25.0, 1e-6);
  EXPECT_NEAR(net_gcd->getTotalCouplingCap(0), 0.0, 1e-6);

  EXPECT_NEAR(sumNetGroundCap(net_bus), 8.25, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_bus), 34.0, 1e-6);
  EXPECT_NEAR(net_bus->getTotalCouplingCap(0), 0.75, 1e-6);

  EXPECT_NEAR(sumNetGroundCap(net_colon), 8.0, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_colon), 12.0, 1e-6);
  EXPECT_NEAR(net_colon->getTotalCouplingCap(0), 0.75, 1e-6);
}

TEST_F(SpefTestFixture, ReadUnmappedSpefWithEscapedNames)
{
  odb::dbNet* net_gcd = odb::dbNet::create(block_, R"(dpath.a_lt_b$in0\[13\])");
  odb::dbNet* net_bus = odb::dbNet::create(block_, "sub/sig.net$1[2]");
  odb::dbNet* net_colon = odb::dbNet::create(block_, "net:colon");

  makePlacedBTerm(net_gcd, "port.in$0[1]", odb::dbIoType::INPUT, 0, 0);
  makePlacedBTerm(net_colon, "port:out", odb::dbIoType::OUTPUT, 8000, 0);

  odb::dbInst* inst_ctrl = makePlacedInst("u_ctrl.reg$0[3]", master_, 1000, 0);
  odb::dbInst* inst_slash
      = makePlacedInst(R"(disolved_top\/leaf)", master_, 3000, 0);
  odb::dbInst* inst_mixed
      = makePlacedInst(R"(b/disolved_block\/leaf$1[0])", master_, 5000, 0);
  odb::dbInst* inst_colon = makePlacedInst("u:colon", master_, 7000, 0);

  inst_ctrl->findITerm("A.0")->connect(net_gcd);
  inst_slash->findITerm("A.0")->connect(net_gcd);
  inst_ctrl->findITerm("Y:1")->connect(net_bus);
  inst_mixed->findITerm("A.0")->connect(net_bus);
  inst_colon->findITerm("A.0")->connect(net_bus);
  inst_colon->findITerm("Y:1")->connect(net_colon);

  ScopedTempFile spef_file("rcx_unmapped");
  spef_file.write(R"(*SPEF "ieee 1481-1999"
*DESIGN "top"
*DATE "12:00:00 Monday December 08, 2026"
*VENDOR "Test"
*PROGRAM "Test"
*VERSION "1.0"
*DESIGN_FLOW "NAME_SCOPE LOCAL" "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*PORTS
port\.in\$0[1] I
port\:out O
*D_NET dpath\.a_lt_b\$in0\[13\] 6
*CONN
*P port\.in\$0[1] I
*I u_ctrl\.reg\$0\[3\]:A\.0 I
*I disolved_top\/leaf:A\.0 I
*CAP
1 port\.in\$0[1] 1.5
2 u_ctrl\.reg\$0\[3\]:A\.0 2.0
3 disolved_top\/leaf:A\.0 2.5
*RES
1 port\.in\$0[1] u_ctrl\.reg\$0\[3\]:A\.0 10.0
2 u_ctrl\.reg\$0\[3\]:A\.0 disolved_top\/leaf:A\.0 15.0
*END
*D_NET sub/sig\.net\$1[2] 9
*CONN
*I u_ctrl\.reg\$0\[3\]:Y\:1 O
*I b/disolved_block\/leaf\$1\[0\]:A\.0 I
*I u\:colon:A\.0 I
*CAP
1 u_ctrl\.reg\$0\[3\]:Y\:1 3.0
2 sub/sig\.net\$1[2]:1 1.25
3 b/disolved_block\/leaf\$1\[0\]:A\.0 1.75
4 u\:colon:A\.0 2.25
5 sub/sig\.net\$1[2]:1 net\:colon:1 0.75
*RES
1 u_ctrl\.reg\$0\[3\]:Y\:1 sub/sig\.net\$1[2]:1 8.0
2 sub/sig\.net\$1[2]:1 b/disolved_block\/leaf\$1\[0\]:A\.0 12.0
3 sub/sig\.net\$1[2]:1 u\:colon:A\.0 14.0
*END
*D_NET net\:colon 8.75
*CONN
*I u\:colon:Y\:1 O
*P port\:out O
*CAP
1 u\:colon:Y\:1 4.0
2 net\:colon:1 1.5
3 port\:out 2.5
4 net\:colon:1 sub/sig\.net\$1[2]:1 0.75
*RES
1 u\:colon:Y\:1 net\:colon:1 5.0
2 net\:colon:1 port\:out 7.0
*END
)");

  const uint32_t nets_read = readSpefFile(spef_file.path());
  EXPECT_EQ(nets_read, 3u);

  EXPECT_TRUE(net_gcd->isSpef());
  EXPECT_TRUE(net_bus->isSpef());
  EXPECT_TRUE(net_colon->isSpef());

  EXPECT_NEAR(sumNetGroundCap(net_gcd), 6.0, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_gcd), 25.0, 1e-6);
  EXPECT_NEAR(sumNetGroundCap(net_bus), 8.25, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_bus), 34.0, 1e-6);
  EXPECT_NEAR(net_bus->getTotalCouplingCap(0), 0.75, 1e-6);
  EXPECT_NEAR(sumNetGroundCap(net_colon), 8.0, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_colon), 12.0, 1e-6);
  EXPECT_NEAR(net_colon->getTotalCouplingCap(0), 0.75, 1e-6);
}

TEST_F(SpefTestFixture, CustomDividerAndExternalEscapes)
{
  odb::dbNet* net_bus = odb::dbNet::create(block_, "top/sub/sig.bus$0[1]");
  odb::dbNet* net_pipe = odb::dbNet::create(block_, "top/slash/fallback");

  makePlacedBTerm(net_bus, "in_bus", odb::dbIoType::INPUT, 0, 0);
  makePlacedBTerm(net_pipe, "in_pipe", odb::dbIoType::INPUT, 0, 1000);

  odb::dbInst* inst_pipe = makePlacedInst("top/u|pipe", master_, 1000, 0);
  odb::dbInst* inst_esc
      = makePlacedInst(R"(top/disolved_top\/leaf)", master_, 2000, 0);

  inst_pipe->findITerm("A.0")->connect(net_bus);
  inst_esc->findITerm("A.0")->connect(net_pipe);

  ScopedTempFile spef_file("rcx_divider");
  spef_file.write(R"(*SPEF "ieee 1481-1999"
*DESIGN "top"
*DATE "12:00:00 Monday December 08, 2026"
*VENDOR "Test"
*PROGRAM "Test"
*VERSION "1.0"
*DESIGN_FLOW "NAME_SCOPE LOCAL" "PIN_CAP NONE"
*DIVIDER |
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*PORTS
in_bus I
in_pipe I
*D_NET top|sub|sig\.bus\$0\[1\] 3.5
*CONN
*P in_bus I
*I top|u\|pipe:A\.0 I
*CAP
1 in_bus 1.5
2 top|u\|pipe:A\.0 2.0
*RES
1 in_bus top|u\|pipe:A\.0 11.0
*END
*D_NET top|slash\/fallback 4.5
*CONN
*P in_pipe I
*I top|disolved_top\/leaf:A\.0 I
*CAP
1 in_pipe 2.0
2 top|disolved_top\/leaf:A\.0 2.5
*RES
1 in_pipe top|disolved_top\/leaf:A\.0 13.0
*END
)");

  const uint32_t nets_read = readSpefFile(spef_file.path());
  EXPECT_EQ(nets_read, 2u);

  EXPECT_TRUE(net_bus->isSpef());
  EXPECT_TRUE(net_pipe->isSpef());
  EXPECT_NEAR(sumNetGroundCap(net_bus), 3.5, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_bus), 11.0, 1e-6);
  EXPECT_NEAR(sumNetGroundCap(net_pipe), 4.5, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_pipe), 13.0, 1e-6);
}

TEST_F(SpefTestFixture, ReadNodeCoordsDoesNotMisclassifyEscapedDelimiterPort)
{
  odb::dbNet* net_a = odb::dbNet::create(block_, "net_a");
  makePlacedBTerm(net_a, "port:0", odb::dbIoType::INPUT, 0, 0);
  odb::dbInst* inst_u0 = makePlacedInst("u0", master_, 2000, 0);
  inst_u0->findITerm("A.0")->connect(net_a);

  ScopedTempFile spef_file("rcx_coords");
  spef_file.write(R"(*SPEF "ieee 1481-1999"
*DESIGN "top"
*DATE "12:00:00 Monday December 08, 2026"
*VENDOR "Test"
*PROGRAM "Test"
*VERSION "1.0"
*DESIGN_FLOW "NAME_SCOPE LOCAL" "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*NAME_MAP
*1 net_a
*2 u0
*PORTS
port\:0 I
*D_NET *1 4.0
*CONN
*P port\:0 I *C 1.250 2.500
*I *2:A\.0 I *C 3.750 4.500
*N *1:1 *C 2.000 3.000
*CAP
1 port\:0 1.0
2 *1:1 1.5
3 *2:A\.0 1.5
*RES
1 port\:0 *1:1 4.0
2 *1:1 *2:A\.0 6.0
*END
)");

  bool rseg_coord = false;
  const uint32_t nets_read
      = readSpefFile(spef_file.path(), "s", false, &rseg_coord);
  EXPECT_EQ(nets_read, 1u);
  EXPECT_TRUE(rseg_coord);
  EXPECT_TRUE(net_a->isSpef());
  EXPECT_FALSE(net_a->isRCDisconnected());
  EXPECT_NEAR(sumNetGroundCap(net_a), 4.0, 1e-6);
  EXPECT_NEAR(sumNetResistance(net_a), 10.0, 1e-6);

  odb::dbRSeg* zrseg = net_a->getZeroRSeg();
  ASSERT_NE(zrseg, nullptr);
  int x = 0;
  int y = 0;
  zrseg->getCoords(x, y);
  EXPECT_EQ(x, 1250);
  EXPECT_EQ(y, 2500);
}

TEST_F(SpefTestFixture, MissingEscapedNetStillErrorsWithRcx0052)
{
  odb::dbNet* net_real = odb::dbNet::create(block_, "real.net$0");
  makePlacedBTerm(net_real, "in_p", odb::dbIoType::INPUT, 0, 0);
  odb::dbInst* inst_u0 = makePlacedInst("u0", master_, 1000, 0);
  inst_u0->findITerm("A.0")->connect(net_real);

  ScopedTempFile spef_file("rcx_missing");
  spef_file.write(R"(*SPEF "ieee 1481-1999"
*DESIGN "top"
*DATE "12:00:00 Monday December 08, 2026"
*VENDOR "Test"
*PROGRAM "Test"
*VERSION "1.0"
*DESIGN_FLOW "NAME_SCOPE LOCAL" "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER []
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*PORTS
in_p I
*D_NET missing\.net\$0 1.0
*CONN
*P in_p I
*I u0:A\.0 I
*CAP
1 in_p 0.5
2 u0:A\.0 0.5
*RES
1 in_p u0:A\.0 1.0
*END
)");

  try {
    readSpefFile(spef_file.path());
    FAIL() << "Expected RCX-0052 error for missing escaped net";
  } catch (const std::runtime_error& err) {
    EXPECT_STREQ(err.what(), "RCX-0052");
  }
}

}  // namespace
}  // namespace rcx
