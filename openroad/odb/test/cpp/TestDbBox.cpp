// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026, The OpenROAD Authors

#include <vector>

#include "gtest/gtest.h"
#include "odb/db.h"
#include "odb/dbTypes.h"
#include "openroad/odb/src/db/dbBox.h"
#include "openroad/odb/src/db/dbSBox.h"
#include "tst/db_fixture.h"

namespace odb {
namespace {

class DbBoxTest : public tst::DbFixture
{
 protected:
  void SetUp() override
  {
    tech_ = dbTech::create(db_.get(), "tech");
    m1_ = dbTechLayer::create(tech_, "M1", dbTechLayerType::ROUTING);
    chip_ = dbChip::create(db_.get(), tech_);
    block_ = dbBlock::create(chip_, "top");
    net_ = dbNet::create(block_, "net");
    swire_ = dbSWire::create(net_, dbWireType::ROUTED);
  }

  dbSBox* makeRect(int x1,
                   int y1,
                   int x2,
                   int y2,
                   dbWireShapeType type = dbWireShapeType::NONE)
  {
    return dbSBox::create(swire_, m1_, x1, y1, x2, y2, type);
  }

  dbSBox* makeOct(int x1,
                  int y1,
                  int x2,
                  int y2,
                  int width,
                  dbWireShapeType type = dbWireShapeType::NONE)
  {
    return dbSBox::create(
        swire_, m1_, x1, y1, x2, y2, type, dbSBox::OCTILINEAR, width);
  }

  static const _dbBox& asBox(const dbSBox* sbox)
  {
    return *reinterpret_cast<const _dbBox*>(sbox);
  }

  static const _dbSBox& asSBox(const dbSBox* sbox)
  {
    return *reinterpret_cast<const _dbSBox*>(sbox);
  }

  template <typename T>
  static void expectStrictWeakOrdering(const std::vector<const T*>& items)
  {
    for (const T* a : items) {
      EXPECT_FALSE(*a < *a);
      for (const T* b : items) {
        if (*a < *b) {
          EXPECT_FALSE(*b < *a);
        }
        for (const T* c : items) {
          if (*a < *b && *b < *c) {
            EXPECT_TRUE(*a < *c);
          }
        }
      }
    }
  }

  dbTech* tech_ = nullptr;
  dbTechLayer* m1_ = nullptr;
  dbChip* chip_ = nullptr;
  dbBlock* block_ = nullptr;
  dbNet* net_ = nullptr;
  dbSWire* swire_ = nullptr;
};

TEST_F(DbBoxTest, OctEqualityUsesActiveUnionMemberOnly)
{
  dbSBox* oct1 = makeOct(10, 10, 20, 20, 6);
  dbSBox* oct2 = makeOct(10, 10, 20, 20, 6);
  // Same center points, differs only in Oct width (A_, bytes 16..19 beyond
  // sizeof(Rect)).
  dbSBox* oct_diff_width = makeOct(10, 10, 20, 20, 10);

  EXPECT_TRUE(asBox(oct1).equal(asBox(oct2)));
  EXPECT_FALSE(asBox(oct1).equal(asBox(oct_diff_width)));

  // Mirror owner/next_box to test _dbBox::operator== directly on distinct
  // objects.
  _dbBox copy1 = asBox(oct1);
  _dbBox copy2 = asBox(oct2);
  _dbBox copy_diff = asBox(oct_diff_width);
  copy2.next_box_ = copy1.next_box_;
  copy_diff.next_box_ = copy1.next_box_;
  EXPECT_TRUE(copy1 == copy2);
  EXPECT_FALSE(copy1 == copy_diff);
}

TEST_F(DbBoxTest, RectAndOctOrderingIsStrictWeak)
{
  dbSBox* rect1 = makeRect(0, 0, 100, 100);
  dbSBox* rect2 = makeRect(10, 10, 200, 200);
  dbSBox* oct_narrow = makeOct(10, 10, 20, 20, 6);
  dbSBox* oct_wide = makeOct(10, 10, 20, 20, 10);
  dbSBox* oct_shifted = makeOct(20, 20, 30, 30, 6);

  EXPECT_FALSE(asBox(rect1).equal(asBox(oct_narrow)));
  EXPECT_FALSE(asBox(oct_narrow).equal(asBox(rect1)));
  EXPECT_TRUE(asBox(rect1) < asBox(oct_narrow));
  EXPECT_FALSE(asBox(oct_narrow) < asBox(rect1));

  EXPECT_TRUE(asBox(oct_narrow) < asBox(oct_wide));
  EXPECT_FALSE(asBox(oct_wide) < asBox(oct_narrow));
  EXPECT_TRUE(asBox(oct_narrow) < asBox(oct_shifted));
  EXPECT_FALSE(asBox(oct_shifted) < asBox(oct_narrow));

  // Tie-break on design_rule_width, layer_mask, and min_spacing.
  dbSBox* oct_drw = makeOct(10, 10, 20, 20, 6);
  oct_drw->setDesignRuleWidth(5);
  dbSBox* oct_mask = makeOct(10, 10, 20, 20, 6);
  oct_mask->setLayerMask(1);
  dbSBox* oct_spc = makeOct(10, 10, 20, 20, 6);
  oct_spc->setMinSpacing(7);

  EXPECT_TRUE(asBox(oct_narrow) < asBox(oct_drw));
  EXPECT_FALSE(asBox(oct_drw) < asBox(oct_narrow));
  EXPECT_TRUE(asBox(oct_narrow) < asBox(oct_mask));
  EXPECT_FALSE(asBox(oct_mask) < asBox(oct_narrow));
  EXPECT_TRUE(asBox(oct_narrow) < asBox(oct_spc));
  EXPECT_FALSE(asBox(oct_spc) < asBox(oct_narrow));

  expectStrictWeakOrdering<_dbBox>({&asBox(rect1),
                                    &asBox(rect2),
                                    &asBox(oct_narrow),
                                    &asBox(oct_wide),
                                    &asBox(oct_shifted),
                                    &asBox(oct_drw),
                                    &asBox(oct_mask),
                                    &asBox(oct_spc)});
}

TEST_F(DbBoxTest, SBoxOrderingIsStrictWeakAcrossFlags)
{
  // wire_type differs in one direction while direction differs in the opposite
  // direction; previously _dbSBox::operator< returned true for both a < b and
  // b < a.
  dbSBox* rect_stripe = makeRect(0, 0, 100, 10, dbWireShapeType::STRIPE);
  dbSBox* oct_ring = makeOct(0, 0, 10, 10, 6, dbWireShapeType::RING);
  dbSBox* oct_stripe = makeOct(0, 0, 10, 10, 6, dbWireShapeType::STRIPE);
  dbSBox* v_rect_none = makeRect(0, 0, 10, 100, dbWireShapeType::NONE);
  dbSBox* h_rect_ring = makeRect(0, 0, 100, 10, dbWireShapeType::RING);

  expectStrictWeakOrdering<_dbSBox>({&asSBox(rect_stripe),
                                     &asSBox(oct_ring),
                                     &asSBox(oct_stripe),
                                     &asSBox(v_rect_none),
                                     &asSBox(h_rect_ring)});
}

}  // namespace
}  // namespace odb
