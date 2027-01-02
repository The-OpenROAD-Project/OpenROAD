// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2023-2025, The OpenROAD Authors

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbSet.h"
#include "openroad/odb/test/cpp/helper/helper.h"

namespace odb {
namespace {

constexpr char kPartition1[] = "CHAIN_1_FALLING_1";
constexpr char kPartition2[] = "CHAIN_1_RISING_1";

template <class>
inline constexpr bool always_false_v = false;

std::string GetName(const std::variant<dbBTerm*, dbITerm*>& pin)
{
  return std::visit(
      [](auto&& pin) {
        using T = std::decay_t<decltype(pin)>;
        if constexpr (std::is_same_v<T, dbBTerm*>) {
          return pin->getName();
        } else if constexpr (std::is_same_v<T, dbITerm*>) {
          return pin->getMTerm()->getName();
        } else {
          static_assert(always_false_v<T>, "non-exhaustive visitor");
        }
      },
      pin);
}

class TestScanChain : public SimpleDbFixture
{
 protected:
  TestScanChain()
  {
    create2LevetDbWithBTerms();
    block_ = db_->getChip()->getBlock();
    dft_ = block_->getDft();

    std::vector<std::string> instances_names = {"i1", "i2", "i3"};

    for (const auto& name : instances_names) {
      instances_.push_back(block_->findInst(name.c_str()));
    }
  }

  void SetUpTmpPath(const std::string& name)
  {
    std::filesystem::create_directory("results");
    tmp_path_ = "results/" + name;
  }

  // Writes a temporal DB and then tries to read the contents back to check if
  // the serialization is working as expected
  dbDatabase* writeReadDb()
  {
    writeDb();
    return readDb();
  }

  void writeDb()
  {
    std::ofstream write;
    write.exceptions(std::ifstream::failbit | std::ifstream::badbit
                     | std::ios::eofbit);
    write.open(tmp_path_, std::ios::binary);
    db_->write(write);
  }

  dbDatabase* readDb()
  {
    dbDatabase* db = dbDatabase::create();
    std::ifstream read;
    read.exceptions(std::ifstream::failbit | std::ifstream::badbit
                    | std::ios::eofbit);
    read.open(tmp_path_, std::ios::binary);
    db->read(read);
    return db;
  }

  dbBlock* block_;
  std::string tmp_path_;
  dbDft* dft_;
  std::vector<dbInst*> instances_;
};

TEST_F(TestScanChain, CreateScanChain)
{
  SetUpTmpPath("CreateScanChain");
  dbInst* inst = block_->findInst("i1");
  dbITerm* iterm = inst->findITerm("a");
  dbBTerm* bterm = block_->findBTerm("IN1");

  dbScanChain* scan_chain = dbScanChain::create(dft_);

  dbScanPartition* scan_partition = dbScanPartition::create(scan_chain);
  scan_partition->setName(kPartition1);
  dbScanList* scan_list = dbScanList::create(scan_partition);

  dbScanInst* scan_inst = scan_list->add(inst);
  scan_inst->setBits(1234);
  scan_inst->setAccessPins({.scan_in = iterm, .scan_out = bterm});

  //*****************************
  dbDatabase* db2 = writeReadDb();
  dbBlock* block2 = db2->getChip()->getBlock();
  dbDft* dft2 = block2->getDft();

  odb::dbSet<dbScanChain> scan_chains2 = dft2->getScanChains();
  EXPECT_EQ(scan_chains2.size(), 1);

  dbScanChain* scan_chain2 = *scan_chains2.begin();
  EXPECT_EQ(std::get<dbBTerm*>(scan_chain2->getScanEnable()), nullptr);

  odb::dbSet<dbScanPartition> scan_partition2
      = scan_chain2->getScanPartitions();
  EXPECT_EQ(scan_partition2.size(), 1);
  EXPECT_EQ(scan_partition2.begin()->getName(), kPartition1);

  odb::dbSet<dbScanList> scan_lists2 = scan_partition2.begin()->getScanLists();
  EXPECT_EQ(scan_lists2.size(), 1);

  odb::dbSet<dbScanInst> scan_insts2 = scan_lists2.begin()->getScanInsts();
  EXPECT_EQ(scan_insts2.size(), 1);
  EXPECT_EQ(std::get<dbBTerm*>(scan_insts2.begin()->getScanEnable()), nullptr);
}

TEST_F(TestScanChain, CreateScanChainWithPartition)
{
  SetUpTmpPath("CreateScanChainWithPartition");
  dbScanChain* scan_chain = dbScanChain::create(dft_);

  std::vector<dbInst*> instances_partition1 = {instances_[0], instances_[1]};
  std::vector<dbInst*> instances_partition2 = {instances_[2]};

  dbScanPartition* partition1 = dbScanPartition::create(scan_chain);
  dbScanPartition* partition2 = dbScanPartition::create(scan_chain);

  partition1->setName(kPartition1);
  partition2->setName(kPartition2);

  for (dbInst* inst : instances_partition1) {
    dbScanList* scan_list = dbScanList::create(partition1);
    dbScanInst* scan_inst = scan_list->add(inst);
    scan_inst->setBits(1);
    dbITerm* iterm = inst->findITerm("a");
    dbITerm* iterm2 = inst->findITerm("o");
    scan_inst->setAccessPins({.scan_in = iterm, .scan_out = iterm2});
  }

  for (dbInst* inst : instances_partition2) {
    dbScanList* scan_list = dbScanList::create(partition2);
    dbScanInst* scan_inst = scan_list->add(inst);
    scan_inst->setBits(1);
    dbITerm* iterm = inst->findITerm("a");
    dbITerm* iterm2 = inst->findITerm("o");
    scan_inst->setAccessPins({.scan_in = iterm, .scan_out = iterm2});
  }

  // 2 partitions, one for the first two instances and one for the last one
  //
  // Partition 1: [i1, i2]
  // Partition 2: [i3]

  //*****************************
  dbDatabase* db2 = writeReadDb();

  dbBlock* block2 = db2->getChip()->getBlock();
  dbDft* dft2 = block2->getDft();

  dbSet<dbScanChain> scan_chains2 = dft2->getScanChains();
  EXPECT_EQ(scan_chains2.size(), 1);

  dbSet<dbScanPartition> scan_partitions2
      = scan_chains2.begin()->getScanPartitions();
  EXPECT_EQ(scan_partitions2.size(), 2);

  auto iterator = scan_partitions2.begin();

  dbScanPartition* partition12 = *iterator;
  ++iterator;
  dbScanPartition* partition22 = *iterator;

  EXPECT_EQ(partition12->getName(), kPartition1);
  EXPECT_EQ(partition22->getName(), kPartition2);

  // check the created instances

  dbSet<dbScanList> scan_lists12 = partition12->getScanLists();
  dbSet<dbScanList> scan_lists22 = partition22->getScanLists();

  int i = 0;
  for (dbScanList* scan_list : scan_lists12) {
    for (dbScanInst* scan_inst : scan_list->getScanInsts()) {
      const dbScanInst::AccessPins& access_pins = scan_inst->getAccessPins();
      EXPECT_EQ(GetName(access_pins.scan_in), "a");
      EXPECT_EQ(GetName(access_pins.scan_out), "o");
      EXPECT_EQ(instances_[i]->getName(), scan_inst->getInst()->getName());
      ++i;
    }
  }

  for (dbScanList* scan_list : scan_lists22) {
    for (dbScanInst* scan_inst : scan_list->getScanInsts()) {
      const dbScanInst::AccessPins& access_pins = scan_inst->getAccessPins();
      EXPECT_EQ(GetName(access_pins.scan_in), "a");
      EXPECT_EQ(GetName(access_pins.scan_out), "o");
      EXPECT_EQ(instances_[i]->getName(), scan_inst->getInst()->getName());
      ++i;
    }
  }
}

TEST_F(TestScanChain, ResetDestroysScanInsts)
{
  SetUpTmpPath("ResetDestroysScanInsts");

  auto build_chain = [this] {
    dbScanChain* scan_chain = dbScanChain::create(dft_);
    dbScanPartition* partition = dbScanPartition::create(scan_chain);
    partition->setName(kPartition1);
    dbScanList* scan_list = dbScanList::create(partition);
    std::vector<uint32_t> ids;
    for (dbInst* inst : instances_) {
      dbScanInst* scan_inst = scan_list->add(inst);
      scan_inst->setBits(1);
      scan_inst->setAccessPins(
          {.scan_in = inst->findITerm("a"), .scan_out = inst->findITerm("o")});
      ids.push_back(scan_inst->getId());
    }
    return ids;
  };

  const std::vector<uint32_t> first_ids = build_chain();
  dft_->setScanInserted(true);

  dft_->reset();
  EXPECT_EQ(dft_->getScanChains().size(), 0);
  EXPECT_FALSE(dft_->isScanInserted());
  for (dbInst* inst : instances_) {
    EXPECT_EQ(inst->getScanInst(), nullptr);
  }

  // The block owns the scan insts. If reset() destroyed them, a new chain
  // reuses their table slots instead of allocating new ones.
  const uint32_t max_first_id = *std::ranges::max_element(first_ids);
  for (const uint32_t id : build_chain()) {
    EXPECT_LE(id, max_first_id);
  }

  dbDatabase* db2 = writeReadDb();
  dbSet<dbScanChain> scan_chains2
      = db2->getChip()->getBlock()->getDft()->getScanChains();
  ASSERT_EQ(scan_chains2.size(), 1);
  dbScanList* scan_list2 = *scan_chains2.begin()
                                ->getScanPartitions()
                                .begin()
                                ->getScanLists()
                                .begin();
  EXPECT_EQ(scan_list2->getScanInsts().size(), instances_.size());
}

}  // namespace
}  // namespace odb
