// Local DB mutation tests: real DePlace/command/checker/Grid/Network, fake UDM.
#include <PlacementDRC.h>
#include <dpl2/DePlace.h>
#include <drc/ImplantLayerChecker.h>
#include <fake_udm.h>
#include <gtest/gtest.h>
#include <infrastructure/Grid.h>
#include <infrastructure/fillerSetting.h>
#include <infrastructure/network.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <testFillerRepairCmd.hh>
#include <tuple>
#include <vector>

#include "E2ETestProvider.h"

namespace {
using namespace dpl2;
namespace frt = dpl2::fillerRepair::test;

struct Fixture
{
  std::unique_ptr<frt::E2ETestProvider> provider = frt::makeE2ETestProvider();
  std::unique_ptr<frt::E2ETestDesign> design;
  std::unique_ptr<DePlace> owned;
  DePlace* dp = nullptr;

  explicit Fixture(bool singleton = false,
                   int ruleWidth = 1,
                   bool doubleHeight = false)
  {
    frt::DesignSetup setup;
    setup.rowOriginX.fill(17);
    setup.implantRuleWidth = ruleWidth;
    setup.doubleHeightRepairLayout = doubleHeight;
    design = provider->createDesign(setup);
    for (int id = 0; id <= 19; ++id) {
      // The placement fixtures use both alternating-row orientations.
      const_cast<eLIB::PhysLibCell&>(design->design()->getLibAcc().getPhysLibCell(id)).symmetry_ = 3;
    }
    if (singleton) {
      // Three adjacent fillers cover six sites; TX5 will release a one-site
      // gap.
      auto& cells = design->desMgr()->cells_;
      const auto old = cells.at(eUNL::LeafCellID(0, 142));
      cells.erase(eUNL::LeafCellID(0, 142));
      for (int i = 0; i < 3; ++i) {
        design->desMgr()->addCell(
            eUNL::LeafCellID(0, 200 + i),
            &design->design()->getLibAcc().getPhysLibCell(3),
            old.origin.getX().getStorage() + 2 * i,
            old.origin.getY().getStorage(),
            old.orient);
      }
    }
    for (auto& [id, cell] : design->desMgr()->cells_) {
      cell.name = "I" + std::to_string(id.getIndexValue());
      cell.origin = eUTL::Point2D(cell.origin.getX(),
                                  cell.origin.getY() + eUTL::UvDist(20));
    }
    if (singleton) {
      design->desMgr()->cells_.at(eUNL::LeafCellID(0, 100)).name
          = "FR_TARGET_103";
    }
    for (auto& row : design->desMgr()->rows_) {
      row.origin_ = eUTL::Point2D(row.origin_.getX(),
                                  row.origin_.getY() + eUTL::UvDist(20));
      row.bbox_.move(eUTL::UvDist(0), eUTL::UvDist(20));
    }
    if (singleton) {
      dp = DePlace::get();
    } else {
      owned = std::make_unique<DePlace>();
      dp = owned.get();
    }
    dp->getFillerSetting()->addFillerCell("FL2 FH2 FS2 FH1 FL2D FH1D");
    dp->getFillerSetting()->setPrefix("TEST_FILL_");
    dp->getNetwork()->updateFillerClassification(*dp->getFillerSetting());
    // Finalize the fixture's static filler configuration before any repairs.
    dp->getPlacementDRC()->addChecker(
        DRCCheckerType::ImplantLayer,
        std::make_unique<ipl::ImplantLayerChecker>(
            dp->getGrid(), design->design(), dp->getNetwork()));
  }

  Node* node(int id)
  {
    return dp->getNetwork()->getNode(eUNL::LeafCellID(0, id));
  }
  ipl::ImplantLayerChecker* checker()
  {
    return dynamic_cast<ipl::ImplantLayerChecker*>(
        dp->getPlacementDRC()->getChecker(DRCCheckerType::ImplantLayer));
  }
  CellChangeRecord remove(int id)
  {
    const Node* old = node(id);
    return {OpType::Delete,
            old->getDbInst(),
            eUTL::UvDist(old->getLeft().v),
            eUTL::UvDist(old->getBottom().v),
            old->getMaster()->getDbMaster(),
            old->getMaster()->getDbMaster(),
            old->getOrient()};
  }
  CellChangeRecord add(std::string name,
                       int master,
                       int x,
                       int y,
                       eUTL::PhysOrientation orient
                       = eUTL::PhysOrientationE::MX)
  {
    return {OpType::Add,
            std::move(name),
            eUTL::UvDist(x),
            eUTL::UvDist(y),
            eLIB::LibCellID(),
            eLIB::LibCellID(0, master),
            orient};
  }
  void createStdAdds(const std::vector<CellChangeRecord>& changes)
  {
    eUNL::NlEditor editor(design->design());
    for (const auto& change : changes) {
      if (change.op_ != OpType::Add || dp->getNetwork()->getMaster(change.new_lib_cell_)->isFiller()) {
        continue;
      }
      eUNL::UnlChange_addCell create(
          &editor, *design->design(), eUNL::UnlChangePhaseE::PRE_CHANGE,
          std::get<std::string>(change.cell_data_),
          design->design()->getLibAcc().getLibCell(change.new_lib_cell_).getMaster(),
          eUTL::Point2D(change.x_ + eUTL::UvDist(17), change.y_ + eUTL::UvDist(20)),
          change.orientation_);
      ASSERT_TRUE(create.feasible());
      create.commit();
    }
  }
  std::string databaseSnapshot()
  {
    std::ostringstream out;
    for (const auto& [id, cell] : design->desMgr()->cells_) {
      out << id.getIndexValue() << ',' << cell.valid << ',' << cell.name << ','
          << cell.master->getLibCellId().getIndexValue() << ','
          << cell.origin.getX().getStorage() << ','
          << cell.origin.getY().getStorage() << ','
          << static_cast<int>(cell.orient.getValue()) << ','
          << static_cast<int>(cell.status) << ';';
    }
    return out.str();
  }
  std::string snapshot()
  {
    std::ostringstream out;
    out << databaseSnapshot();
    for (const auto& [id, cell] : dp->getNetwork()->getNodes()) {
      out << id << ',' << cell->getDbInst().getIndexValue() << ','
          << cell->getMaster()->getId() << ',' << cell->getLeft().v << ','
          << cell->getBottom().v << ','
          << static_cast<int>(cell->getOrient().getValue()) << ';';
    }
    for (GridY y{0}; y < dp->getGrid()->getRowCount(); ++y) {
      for (GridX x{0}; x < dp->getGrid()->getRowSiteCount(); ++x) {
        const Pixel* p = dp->getGrid()->gridPixel(x, y);
        out << p->cell << ',' << p->padding_reserved_by << ',' << p->util
            << ';';
      }
    }
    return out.str();
  }
  void consistent()
  {
    std::set<int> dbIds;
    for (const auto& [id, cell] : dp->getNetwork()->getNodes()) {
      ASSERT_EQ(cell->getId(), id);
      ASSERT_EQ(dp->getNetwork()->getNode(cell->getDbInst()), cell.get());
      ASSERT_TRUE(dbIds.insert(cell->getDbInst().getIndexValue()).second);
      const auto physical = design->desMgr()->getPhysCell(cell->getDbInst());
      ASSERT_TRUE(physical.isValid());
      EXPECT_TRUE(cell->isPlaced());
      if (cell->isFiller()) {
        EXPECT_EQ(physical.getPhysMaster().getLibCellId(), cell->getMaster()->getDbMaster());
        EXPECT_EQ(physical.getOrient(), cell->getOrient());
        EXPECT_EQ(physical.getStatus(), eUNL::PhysObjStatus::PLACED);
        EXPECT_EQ(physical.getOrigin().getX().getStorage(), cell->getLeft().v + 17);
        EXPECT_EQ(physical.getOrigin().getY().getStorage(), cell->getBottom().v + 20);
      }
      EXPECT_EQ(cell->isFiller(), cell->getMaster()->isFiller());
      const auto box = dp->getGrid()->gridCovering(cell.get());
      for (GridY y = box.ylo; y < box.yhi; ++y) {
        for (GridX x = box.xlo; x < box.xhi; ++x) {
          ASSERT_EQ(dp->getGrid()->gridPixel(x, y)->cell, cell.get());
        }
      }
    }
    for (const auto& [id, physical] : design->desMgr()->cells_) {
      if (dp->getNetwork()->getMaster(physical.master->getLibCellId())->isFiller()) {
        EXPECT_EQ(dp->getNetwork()->getNode(id) != nullptr, physical.valid);
      }
    }
    for (GridY y{0}; y < dp->getGrid()->getRowCount(); ++y) {
      for (GridX x{0}; x < dp->getGrid()->getRowSiteCount(); ++x) {
        const auto* pixel = dp->getGrid()->gridPixel(x, y);
        for (const auto* cell : {pixel->cell, pixel->padding_reserved_by}) {
          if (cell != nullptr) {
            EXPECT_EQ(dp->getNetwork()->getNode(cell->getId()), cell);
          }
        }
      }
    }
  }
};

TEST(DePlaceCommit, DefaultConstructorInitializesGridBeforeChecker)
{
  const auto provider = frt::makeE2ETestProvider();
  const auto design = provider->createDesign({});
  DePlace dp;
  const auto* checker = dynamic_cast<ipl::ImplantLayerChecker*>(
      dp.getPlacementDRC()->getChecker(DRCCheckerType::ImplantLayer));
  ASSERT_NE(checker, nullptr);
  EXPECT_TRUE(checker->getDiags().empty());
  ASSERT_FALSE(checker->getMasterItems().empty());
  const Node* target
      = dp.getNetwork()->getNode(design->cell(frt::CellRole::Target));
  ASSERT_NE(target, nullptr);
  const auto master = target->getMaster()->getDbMaster();
  const ipl::CheckRequest request{target,
                                  dp.getGrid()->gridX(target),
                                  dp.getGrid()->gridSnapDownY(target),
                                  target->getOrient(),
                                  {{OpType::Delete,
                                    target->getDbInst(),
                                    eUTL::UvDist(target->getLeft().v),
                                    eUTL::UvDist(target->getBottom().v),
                                    master,
                                    master,
                                    target->getOrient()}}};
  EXPECT_TRUE(checker->checkDirect(request).isLegal);
}

TEST(DePlaceCommit, StdReplacementAndRemovalOnlyUpdateTheLivePlacement)
{
  Fixture f;
  Node* original = f.node(122);
  const auto id = original->getDbInst();
  const auto udmBefore = f.databaseSnapshot();
  for (int masterId : {2, 1, 2}) {
    std::vector<CellChangeRecord> changes;
    ASSERT_TRUE(f.dp->isLegal(id, eLIB::LibCellID(0, masterId), changes));
    ASSERT_TRUE(f.dp->commit(changes));
    EXPECT_EQ(f.node(122), original);
    EXPECT_EQ(original->getMaster()->getDbMaster(), eLIB::LibCellID(0, masterId));
    EXPECT_EQ(f.databaseSnapshot(), udmBefore);
    f.consistent();
  }
  ASSERT_TRUE(f.dp->commit({f.remove(122)}));
  EXPECT_EQ(f.node(122), nullptr);
  EXPECT_EQ(f.databaseSnapshot(), udmBefore);
  for (int col = 8; col < 12; ++col) {
    EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{col}, GridY{2})->cell, nullptr);
  }
  f.consistent();
}

TEST(DePlaceCommit, MixedTransactionsKeepStdUdmUntouchedAndUpdateFillerUdm)
{
  Fixture f;
  auto standard = f.remove(122);
  standard.op_ = OpType::Replace;
  standard.new_lib_cell_ = eLIB::LibCellID(0, 2);
  auto filler = f.remove(103);
  filler.op_ = OpType::Replace;
  filler.new_lib_cell_ = eLIB::LibCellID(0, 4);
  const auto before = f.snapshot();
  EXPECT_FALSE(f.dp->commit({standard, filler, f.add("OUT_OF_BOUNDS", 3, 20, 0)}));
  EXPECT_EQ(f.snapshot(), before);
  ASSERT_TRUE(f.dp->commit({standard, filler}));
  EXPECT_EQ(f.node(122)->getMaster()->getDbMaster(), eLIB::LibCellID(0, 2));
  EXPECT_EQ(f.design->desMgr()->getPhysCell(eUNL::LeafCellID(0, 122)).getPhysMaster().getLibCellId(),
            eLIB::LibCellID(0, 1));
  EXPECT_EQ(f.design->desMgr()->getPhysCell(eUNL::LeafCellID(0, 103)).getPhysMaster().getLibCellId(),
            eLIB::LibCellID(0, 4));
  f.consistent();
}

TEST(DePlaceCommit, StdAddsBindCallerCreatedInstancesWithoutWritingUdm)
{
  Fixture f;
  ASSERT_TRUE(f.dp->commit({f.remove(122)}));
  const auto add = f.add("CALLER_STD", 1, 8, 2 * frt::kRowHeight);
  f.createStdAdds({add});
  auto& physical = f.design->desMgr()->cells_.rbegin()->second;
  const auto id = f.design->desMgr()->cells_.rbegin()->first;
  physical.origin = eUTL::Point2D(eUTL::UvDist(0), eUTL::UvDist(0));
  physical.orient = eUTL::PhysOrientationE::R0;
  physical.status = eUNL::PhysObjStatus::UNKNOWN;
  const auto udmBefore = f.databaseSnapshot();
  ASSERT_TRUE(f.dp->commit({add}));
  Node* node = f.dp->getNetwork()->getNode(id);
  ASSERT_NE(node, nullptr);
  EXPECT_EQ(node->getLeft().v, 8);
  EXPECT_EQ(node->getBottom().v, 2 * frt::kRowHeight);
  EXPECT_EQ(node->getOrient(), add.orientation_);
  EXPECT_EQ(f.databaseSnapshot(), udmBefore);
  f.consistent();
  std::vector<CellChangeRecord> changes;
  ASSERT_TRUE(f.dp->isLegal(id, eLIB::LibCellID(0, 2), changes));
  ASSERT_TRUE(f.dp->commit(changes));
  EXPECT_EQ(node->getMaster()->getDbMaster(), eLIB::LibCellID(0, 2));
  EXPECT_EQ(f.databaseSnapshot(), udmBefore);
  const auto beforeRepeat = f.snapshot();
  EXPECT_FALSE(f.dp->commit({add}));
  EXPECT_EQ(f.snapshot(), beforeRepeat);
  f.consistent();
}

TEST(DePlaceCommit, InvalidStdAddIdentitiesRejectTheWholeBatch)
{
  Fixture f;
  auto replacement = f.remove(122);
  replacement.op_ = OpType::Replace;
  replacement.new_lib_cell_ = eLIB::LibCellID(0, 2);
  const auto add = f.add("CALLER_STD", 18, 18, 0);
  const std::vector<CellChangeRecord> changes{replacement, f.remove(103), add};
  const auto reject = [&](const std::vector<CellChangeRecord>& batch) {
    const auto before = f.snapshot();
    EXPECT_FALSE(f.dp->commit(batch));
    EXPECT_EQ(f.snapshot(), before);
  };
  reject(changes);  // Missing caller-created instance.
  auto& physical = f.design->desMgr()->addCell(
      eUNL::LeafCellID(0, 900), &f.design->design()->getLibAcc().getPhysLibCell(16),
      0, 0, eUTL::PhysOrientationE::R0, eUNL::PhysObjStatus::UNKNOWN, "CALLER_STD");
  reject(changes);  // Master does not match the requested std Add.
  physical.master = &f.design->design()->getLibAcc().getPhysLibCell(18);
  physical.status = eUNL::PhysObjStatus::LOC_FIXED;
  reject(changes);
  physical.status = eUNL::PhysObjStatus::UNKNOWN;
  reject({replacement, f.remove(103), add, add});
  reject({f.remove(103), f.add("I122", 1, 8, 2 * frt::kRowHeight)});
  f.design->desMgr()->addCell(
      eUNL::LeafCellID(0, 901), physical.master, 0, 0,
      eUTL::PhysOrientationE::R0, eUNL::PhysObjStatus::UNKNOWN, "CALLER_STD");
  reject(changes);  // Ambiguous names cannot silently choose an identity.
}

TEST(DePlaceCommit, StdMovesExchangeFootprintsWithoutErasingEarlierResults)
{
  Fixture f;
  Node* first = f.node(110);
  Node* second = f.node(112);
  const auto udmBefore = f.databaseSnapshot();
  for (int pass = 0; pass < 2; ++pass) {
    auto a = f.remove(110);
    auto b = f.remove(112);
    a.op_ = b.op_ = OpType::Replace;
    a.x_ = eUTL::UvDist(second->getLeft().v);
    b.x_ = eUTL::UvDist(first->getLeft().v);
    a.orientation_ = eUTL::PhysOrientationE::MY;
    ASSERT_TRUE(f.dp->commit({a, b}));
    EXPECT_EQ(f.node(110), first);
    EXPECT_EQ(f.node(112), second);
    EXPECT_EQ(first->getLeft().v, a.x_.getStorage());
    EXPECT_EQ(second->getLeft().v, b.x_.getStorage());
    EXPECT_EQ(first->getOrient(), a.orientation_);
    EXPECT_EQ(f.databaseSnapshot(), udmBefore);
    f.consistent();
  }
}

TEST(DePlaceCommit, StdReplacementPreflightsInstancePadding)
{
  Fixture f;
  f.dp->setPadding(f.node(122)->getDbInst(), 0, 1);
  auto replacement = f.remove(122);
  replacement.op_ = OpType::Replace;
  replacement.new_lib_cell_ = eLIB::LibCellID(0, 2);
  const auto before = f.snapshot();
  EXPECT_FALSE(f.dp->commit({replacement}));
  EXPECT_EQ(f.snapshot(), before);
  ASSERT_TRUE(f.dp->commit({replacement, f.remove(123)}));
  EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{12}, GridY{2})->padding_reserved_by, f.node(122));
  f.consistent();
}

TEST(DePlaceCommit, IsLegalReturnsTheTargetAndFillerRepairsAsOneTransaction)
{
  for (int ruleWidth : {1, 6}) {
    Fixture f(false, ruleWidth);
    const auto before = f.snapshot();
    const auto targetId = f.node(122)->getDbInst();
    const int networkId = f.node(122)->getId();
    std::vector<CellChangeRecord> changes;
    ASSERT_TRUE(f.dp->isLegal(targetId, eLIB::LibCellID(0, 2), changes));
    EXPECT_EQ(f.snapshot(), before);
    ASSERT_EQ(changes.size(), ruleWidth == 1 ? 1u : 2u);
    int targets = 0;
    for (const auto& change : changes) {
      EXPECT_EQ(change.op_, OpType::Replace);
      const auto id = std::get<eUNL::LeafCellID>(change.cell_data_);
      if (id == targetId) {
        ++targets;
        EXPECT_EQ(change.orig_lib_cell_, eLIB::LibCellID(0, 1));
        EXPECT_EQ(change.new_lib_cell_, eLIB::LibCellID(0, 2));
        EXPECT_EQ(change.x_, eUTL::UvDist(8));
        EXPECT_EQ(change.y_, eUTL::UvDist(2 * frt::kRowHeight));
        EXPECT_EQ(change.orientation_, f.node(122)->getOrient());
      } else {
        ASSERT_NE(f.dp->getNetwork()->getNode(id), nullptr);
        EXPECT_TRUE(f.dp->getNetwork()->getNode(id)->isFiller());
      }
    }
    EXPECT_EQ(targets, 1);
    ASSERT_TRUE(f.dp->commit(changes));
    EXPECT_EQ(f.node(122)->getId(), networkId);
    EXPECT_EQ(f.node(122)->getDbInst(), targetId);
    EXPECT_EQ(f.node(122)->getMaster()->getDbMaster(), eLIB::LibCellID(0, 2));
    f.consistent();
  }
}

TEST(DePlaceCommit, IsLegalPreservesExistingOutputAndDoesNotPublishRejectedChanges)
{
  Fixture f;
  const auto before = f.snapshot();
  const auto sentinel = f.add("PENDING", 18, 19, 0);
  std::vector<CellChangeRecord> changes{sentinel};
  EXPECT_FALSE(f.dp->isLegal(f.node(122)->getDbInst(), eLIB::LibCellID(0, 12), changes));
  ASSERT_EQ(changes.size(), 1u);
  EXPECT_EQ(changes.front().cell_data_, sentinel.cell_data_);
  EXPECT_EQ(f.snapshot(), before);
  ASSERT_TRUE(f.dp->isLegal(f.node(122)->getDbInst(), eLIB::LibCellID(0, 1), changes));
  ASSERT_EQ(changes.size(), 2u);
  EXPECT_EQ(changes.front().cell_data_, sentinel.cell_data_);
  EXPECT_EQ(changes.back().op_, OpType::Replace);
  EXPECT_EQ(changes.back().cell_data_, CellData{f.node(122)->getDbInst()});
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, MissingPinAnchorDoesNotPublishOrMutate)
{
  Fixture f;
  const auto before = f.snapshot();
  const auto sentinel = f.add("PENDING", 18, 19, 0);
  std::vector<CellChangeRecord> changes{sentinel};
  EXPECT_EQ(f.dp->findLeg(eUNL::PinID(0, 9999), nullptr, 0,
                         eLIB::LibCellID(0, 18), changes),
            (std::pair<int, int>{-1, -1}));
  ASSERT_EQ(changes.size(), 1u);
  EXPECT_EQ(changes.front().cell_data_, sentinel.cell_data_);
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, FindLegReturnsCompleteExactAndNonExactTransactions)
{
  for (bool doubleHeight : {false, true}) {
    for (bool exact : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "doubleHeight=" << doubleHeight << " exact=" << exact);
      Fixture f(false, 1, doubleHeight);
      const int x = doubleHeight ? 6 : 18;
      const int row = doubleHeight ? 2 : 0;
      const int targetMaster = exact ? (doubleHeight ? 17 : 16) : 18;
      const auto pinId = eUNL::PinID(0, 900);
      f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 17 + x, 20 + row * frt::kRowHeight);
      const auto before = f.snapshot();
      std::vector<CellChangeRecord> changes;
      const auto position = f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, targetMaster), changes);
      ASSERT_NE(position, (std::pair<int, int>{-1, -1}));
      EXPECT_EQ(f.snapshot(), before);
      // Search may select a neighboring row; validate the actual chosen footprint.
      const Node* replaced = f.dp->getGrid()->gridPixel(GridX{position.first},
          GridY{position.second / frt::kRowHeight})->cell;
      ASSERT_NE(replaced, nullptr);
      ASSERT_TRUE(replaced->isFiller());
      const auto deletedId = replaced->getDbInst();
      int targetAdds = 0;
      int fillerAdds = 0;
      int deletes = 0;
      for (const auto& change : changes) {
        if (change.op_ == OpType::Delete) {
          ++deletes;
          EXPECT_EQ(change.cell_data_, CellData{deletedId});
        } else if (change.op_ == OpType::Add) {
          EXPECT_TRUE(std::holds_alternative<std::string>(change.cell_data_));
          if (change.new_lib_cell_ == eLIB::LibCellID(0, targetMaster)) {
            ++targetAdds;
            EXPECT_EQ(change.x_.getStorage(), position.first);
            EXPECT_EQ(change.y_.getStorage(), position.second);
          } else {
            ++fillerAdds;
            EXPECT_TRUE(f.dp->getNetwork()->getMaster(change.new_lib_cell_)->isFiller());
          }
        }
      }
      EXPECT_EQ(targetAdds, 1);
      EXPECT_EQ(deletes, 1);
      EXPECT_EQ(fillerAdds == 0, exact);
      f.createStdAdds(changes);
      ASSERT_TRUE(f.dp->commit(changes));
      EXPECT_EQ(f.dp->getNetwork()->getNode(deletedId), nullptr);
      const auto* target = f.dp->getGrid()->gridPixel(GridX{position.first},
          GridY{position.second / frt::kRowHeight})->cell;
      ASSERT_NE(target, nullptr);
      EXPECT_EQ(target->getMaster()->getDbMaster(), eLIB::LibCellID(0, targetMaster));
      f.consistent();
    }
  }
}

TEST(DePlaceCommit, FindLegPinSearchStartsAtPinInShiftedCore)
{
  Fixture f(false, 1);
  const int y = 4 * frt::kRowHeight;
  ASSERT_TRUE(f.dp->commit({f.remove(142), f.add("F0", 3, 12, y),
                           f.add("F1", 3, 14, y), f.add("F2", 3, 16, y)}));
  const auto pinId = eUNL::PinID(0, 900);
  f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 17 + 12, 20 + y);
  const auto before = f.snapshot();
  std::vector<CellChangeRecord> changes;
  // Multiple fillers are in range, but the pin's site should be tried first.
  EXPECT_EQ(f.dp->findLeg(pinId, nullptr, 4, eLIB::LibCellID(0, 16), changes),
            (std::pair<int, int>{12, y}));
  ASSERT_EQ(changes.size(), 2u);
  EXPECT_EQ(changes.front().op_, OpType::Delete);
  EXPECT_EQ(changes.back().op_, OpType::Add);
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, FindLegNamesAvoidLiveAndPendingAddsAndRemainDeterministic)
{
  Fixture f;
  const auto pinId = eUNL::PinID(0, 900);
  f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 35, 20);
  std::vector<CellChangeRecord> first;
  const auto position = f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, 18), first);
  ASSERT_NE(position, (std::pair<int, int>{-1, -1}));
  const auto target = std::find_if(first.begin(), first.end(), [](const auto& change) {
    return change.op_ == OpType::Add && change.new_lib_cell_ == eLIB::LibCellID(0, 18);
  });
  ASSERT_NE(target, first.end());
  const auto baseName = std::get<std::string>(target->cell_data_);
  f.design->desMgr()->cells_.at(eUNL::LeafCellID(0, 100)).name = baseName;
  const auto sentinel = f.add(baseName + "_1", 18, 0, 0);
  std::vector<CellChangeRecord> changes{sentinel};
  const auto before = f.snapshot();
  ASSERT_EQ(f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, 18), changes), position);
  ASSERT_EQ(changes.size(), first.size() + 1);
  EXPECT_EQ(changes.front().cell_data_, sentinel.cell_data_);
  EXPECT_EQ(std::get<std::string>(changes.back().cell_data_), baseName + "_2");
  std::vector<CellChangeRecord> repeated{sentinel};
  ASSERT_EQ(f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, 18), repeated), position);
  EXPECT_EQ(repeated.back().cell_data_, changes.back().cell_data_);
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, FindLegBufferInsertionFillsBothSidesOfTwoDeletedFillers)
{
  // Before: [       F16      ][       F16      ]
  // After:  [F4][1][      BUF16     ][  F8  ][F3]
  constexpr int site = 114, height = 480, ox = 17, oy = 20;
  fake_udm::DesignDb db;
  db.coreSite.name_ = "core";
  db.coreSite.width_ = eUTL::UvDist(site);
  db.coreSite.height_ = eUTL::UvDist(height);
  auto& wide = db.addMaster("F16", 0, 16 * site, height, true);
  auto& buffer = db.addMaster("BUF16", 1, 16 * site, height, false);
  auto& narrow = db.addMaster("BUF2", 10, 2 * site, height, false);
  wide.symmetry_ = buffer.symmetry_ = narrow.symmetry_ = 3;
  for (int width : {8, 4, 3, 2, 1}) {
    db.addMaster("F" + std::to_string(width), 1 + width, width * site, height, true).symmetry_ = 3;
  }
  for (int row = 0; row < 5; ++row) {
    auto& physical = db.desMgr().addRow(ox, oy + row * height, site, height, 32 * site);
    physical.site_.name_ = db.coreSite.name_;
    physical.orient_ = row % 2 ? eUTL::PhysOrientationE::R0 : eUTL::PhysOrientationE::MX;
    for (int side : {0, 1}) {
      const int id = 135 + 2 * row + side;
      db.desMgr().addCell(eUNL::LeafCellID(0, id), &wide, ox + side * 16 * site, oy + row * height,
                          physical.orient_, eUNL::PhysObjStatus::PLACED, "FILLER_" + std::to_string(id));
    }
  }
  const eUNL::PinID pin(0, 900);
  db.desMgr().addPin(eUNL::PhysPinID(pin), ox + 5 * site, oy + 2 * height);
  db.activate();
  const auto configure = [&](DePlace& dp, const char* masters) {
    dp.getFillerSetting()->addFillerCell(masters);
    dp.getNetwork()->updateFillerClassification(*dp.getFillerSetting());
    dp.getPlacementDRC()->addChecker(DRCCheckerType::ImplantLayer,
        std::make_unique<ipl::ImplantLayerChecker>(dp.getGrid(), &db.design, dp.getNetwork()));
  };

  std::vector<CellChangeRecord> changes;
  {
    DePlace limited;
    configure(limited, "F16 F8 F3");  // Only the right gap (8 + 3) can be tiled.
    EXPECT_EQ(limited.findLeg(pin, nullptr, 0, buffer.getLibCellId(), changes), std::make_pair(-1, -1));
    ASSERT_TRUE(changes.empty());
  }
  DePlace dp;
  configure(dp, "F16 F8 F4 F3 F2 F1");
  ASSERT_EQ(dp.findLeg(pin, nullptr, 0, buffer.getLibCellId(), changes), std::make_pair(5 * site, 2 * height));
  ASSERT_EQ(changes.size(), 7u);
  std::vector<int> starts;
  for (const auto& change : changes) {
    if (change.op_ == OpType::Add && change.new_lib_cell_ != buffer.getLibCellId()) {
      starts.push_back(change.x_.getStorage());
    }
  }
  EXPECT_EQ(starts, (std::vector<int>{0, 4 * site, 21 * site, 29 * site}));
  ASSERT_EQ(changes.back().op_, OpType::Add);
  ASSERT_EQ(changes.back().new_lib_cell_, buffer.getLibCellId());
  const eUNL::LeafCellID bufferId(0, 901);
  db.desMgr().addCell(bufferId, &buffer, ox + 5 * site, oy + 2 * height, changes.back().orientation_,
                      eUNL::PhysObjStatus::PLACED, std::get<std::string>(changes.back().cell_data_));

  // Simulate losing both left Adds or just the first one between findLeg and commit.
  for (int limit : {5, 4}) {
    auto incomplete = changes;
    std::erase_if(incomplete, [&](const auto& c) { return c.op_ == OpType::Add && c.x_.getStorage() < limit * site; });
    ASSERT_FALSE(dp.commit(incomplete));
    EXPECT_EQ(dp.getNetwork()->getNode(bufferId), nullptr);
    for (int id : {139, 140}) {
      EXPECT_TRUE(db.desMgr().getPhysCell(eUNL::LeafCellID(0, id)).isValid());
    }
  }
  ASSERT_TRUE(dp.commit(changes));
  for (int col = 0; col < 32; ++col) {
    const Node* node = dp.getGrid()->gridPixel(GridX{col}, GridY{2})->cell;
    ASSERT_NE(node, nullptr) << "col=" << col;
    EXPECT_EQ(node->isFiller(), col < 5 || col >= 21);
    EXPECT_EQ(dp.getNetwork()->getNode(node->getDbInst()), node);
    const auto& cell = db.desMgr().cells_.at(node->getDbInst());
    EXPECT_TRUE(cell.valid);
    EXPECT_EQ(cell.origin.getX().getStorage(), ox + node->getLeft().v);
    EXPECT_EQ(cell.origin.getY().getStorage(), oy + 2 * height);
    EXPECT_EQ(cell.master->getLibCellId(), node->getMaster()->getDbMaster());
  }

  // A second ECO splits the first new F4 into F1, BUF2, F1.
  const eUNL::PinID nextPin(0, 902);
  db.desMgr().addPin(eUNL::PhysPinID(nextPin), ox + site, oy + 2 * height);
  changes.clear();
  ASSERT_EQ(dp.findLeg(nextPin, nullptr, 0, narrow.getLibCellId(), changes), std::make_pair(site, 2 * height));
  ASSERT_EQ(changes.size(), 4u);
  db.desMgr().addCell(eUNL::LeafCellID(0, 950), &narrow, ox + site, oy + 2 * height, changes.back().orientation_,
                      eUNL::PhysObjStatus::PLACED, std::get<std::string>(changes.back().cell_data_));
  ASSERT_TRUE(dp.commit(changes));
  for (int col = 0; col < 5; ++col) {
    const auto* node = dp.getGrid()->gridPixel(GridX{col}, GridY{2})->cell;
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->isFiller(), col == 0 || col >= 3);
  }
}

TEST(DePlaceCommit, StdAddPaddingCannotReplaceFillerAndUnrelatedDeletesMayLeaveSpace)
{
  Fixture f;
  const auto buffer = f.add("BUF", 18, 18, 0);
  f.createStdAdds({buffer});
  f.dp->setPaddingGlobal(0, 1);
  const auto before = f.snapshot();
  ASSERT_FALSE(f.dp->commit({buffer, f.remove(103)}));
  EXPECT_EQ(f.snapshot(), before);

  f.dp->setPaddingGlobal(0, 0);
  ASSERT_TRUE(f.dp->commit({buffer, f.remove(103), f.add("F1", 10, 19, 0), f.remove(113)}));
  EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{18}, GridY{1})->cell, nullptr);
  f.consistent();
}

TEST(DePlaceCommit, FindLegMergesMultipleDeletesAndReusesTheCommittedGap)
{
  Fixture f;
  auto& lib = f.design->design()->getLibAcc();
  for (int id : {8, 18}) {
    const_cast<eLIB::PhysLibCell&>(lib.getPhysLibCell(id)).symmetry_ = 3;
  }
  ASSERT_TRUE(f.dp->commit({f.remove(142), f.add("F0", 3, 12, 4 * frt::kRowHeight),
      f.add("F1", 3, 14, 4 * frt::kRowHeight), f.add("F2", 3, 16, 4 * frt::kRowHeight)}));
  const auto pinId = eUNL::PinID(0, 900);
  f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 29, 20 + 4 * frt::kRowHeight);
  const auto before = f.snapshot();
  std::vector<CellChangeRecord> changes;
  ASSERT_NE(f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, 8), changes),
            (std::pair<int, int>{-1, -1}));
  EXPECT_EQ(f.snapshot(), before);
  std::set<eUNL::LeafCellID> deleted;
  const CellChangeRecord* gap = nullptr;
  for (const auto& change : changes) {
    if (change.op_ == OpType::Delete) {
      EXPECT_TRUE(deleted.insert(std::get<eUNL::LeafCellID>(change.cell_data_)).second);
    } else if (change.op_ == OpType::Add && f.dp->getNetwork()->getMaster(change.new_lib_cell_)->isFiller()) {
      ASSERT_EQ(gap, nullptr);
      gap = &change;
    }
  }
  EXPECT_EQ(deleted.size(), 3u);
  ASSERT_NE(gap, nullptr);
  const int gapX = gap->x_.getStorage();
  const int gapY = gap->y_.getStorage();
  auto* checker = f.checker();
  f.createStdAdds(changes);
  ASSERT_TRUE(f.dp->commit(changes));
  for (const auto id : deleted) {
    EXPECT_EQ(f.dp->getNetwork()->getNode(id), nullptr);
  }
  f.consistent();
  const auto gapId = f.dp->getGrid()->gridPixel(GridX{gapX}, GridY{gapY / frt::kRowHeight})->cell->getDbInst();
  f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 17 + gapX, 20 + gapY);
  changes.clear();
  ASSERT_EQ(f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, 18), changes),
            (std::pair<int, int>{gapX, gapY}));
  ASSERT_EQ(changes.size(), 2u);
  EXPECT_EQ(changes.front().op_, OpType::Delete);
  EXPECT_EQ(changes.front().cell_data_, CellData{gapId});
  f.createStdAdds(changes);
  ASSERT_TRUE(f.dp->commit(changes));
  EXPECT_EQ(f.checker(), checker);
  EXPECT_EQ(f.dp->getNetwork()->getNode(gapId), nullptr);
  f.consistent();
}

TEST(DePlaceCommit, FindLegFailureLeavesPlacementAndExistingOutputUntouched)
{
  Fixture f;
  const auto pinId = eUNL::PinID(0, 900);
  f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 17, 20);
  const auto sentinel = f.add("PENDING", 18, 19, 0);
  std::vector<CellChangeRecord> changes{sentinel};
  const auto before = f.snapshot();
  EXPECT_EQ(f.dp->findLeg(pinId, nullptr, 0, eLIB::LibCellID(0, 18), changes),
            (std::pair<int, int>{-1, -1}));
  ASSERT_EQ(changes.size(), 1u);
  EXPECT_EQ(changes.front().cell_data_, sentinel.cell_data_);
  EXPECT_EQ(f.snapshot(), before);
  // An empty voltage area has no candidate, even when the pin is over fillers.
  eUNL::VoltageArea emptyArea;
  f.design->desMgr()->addPin(eUNL::PhysPinID(pinId), 35, 20);
  EXPECT_EQ(f.dp->findLeg(pinId, &emptyArea, 0, eLIB::LibCellID(0, 18), changes),
            (std::pair<int, int>{-1, -1}));
  ASSERT_EQ(changes.size(), 1u);
  EXPECT_EQ(changes.front().cell_data_, sentinel.cell_data_);
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, GapAddsAndSecondRepairUseTheSameLiveChecker)
{
  Fixture f;
  ASSERT_NE(f.checker(), nullptr);
  Node* old = f.node(103);
  ASSERT_NE(old, nullptr);
  auto* checker = f.checker();
  const int oldNetworkId = old->getId();
  Node target = *old;
  target.setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 18)));
  target.setType(Node::CELL);
  target.setWidth(DbuX{1});
  target.setPlaced(false);
  std::vector<CellChangeRecord> overlays{f.remove(103)};
  std::vector<CellChangeRecord> changes;
  ASSERT_TRUE(checker->check(
      &target, GridX{18}, GridY{0}, target.getOrient(), changes, overlays));
  ASSERT_EQ(changes.size(), 2u);
  const auto added = std::find_if(changes.begin(), changes.end(), [](const auto& change) {
    return change.op_ == OpType::Add;
  });
  ASSERT_NE(added, changes.end());
  EXPECT_EQ(std::get<std::string>(added->cell_data_).find("TEST_FILL_"), 0u);
  EXPECT_EQ(std::count_if(changes.begin(), changes.end(), [](const auto& change) {
    return change.op_ == OpType::Delete;
  }), 1);
  auto transaction = changes;  // order-independent final-occupancy preflight
  transaction.push_back(f.add("NEW_STD", 18, 18, 0));
  f.createStdAdds(transaction);
  ASSERT_TRUE(f.dp->commit(transaction));
  EXPECT_EQ(f.node(103), nullptr);
  EXPECT_EQ(f.dp->getNetwork()->getNode(oldNetworkId), nullptr);
  f.consistent();
  Node* gap = f.dp->getGrid()->gridPixel(GridX{19}, GridY{0})->cell;
  ASSERT_NE(gap, nullptr);
  ASSERT_TRUE(gap->isFiller());
  const auto gapId = gap->getDbInst();
  EXPECT_GT(gapId.getIndexValue(), 143);
  target = *gap;
  target.setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 18)));
  target.setType(Node::CELL);
  target.setPlaced(false);
  overlays = {f.remove(gapId.getIndexValue())};
  changes.clear();
  ASSERT_TRUE(checker->check(
      &target, GridX{19}, GridY{0}, target.getOrient(), changes, overlays));
  EXPECT_EQ(f.checker(), checker);
  ASSERT_EQ(changes.size(), 1u);
  EXPECT_EQ(changes.front().op_, OpType::Delete);
  EXPECT_EQ(changes.front().cell_data_, CellData{gapId});
  transaction = changes;
  transaction.push_back(f.add("SECOND_STD", 18, 19, 0));
  f.createStdAdds(transaction);
  ASSERT_TRUE(f.dp->commit(transaction));
  f.consistent();
  const auto before = f.snapshot();
  EXPECT_FALSE(f.dp->commit(transaction));
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, TwoRowDeletionCommitsTheEntireLShapedGap)
{
  Fixture f(false, 1, true);
  // Prefer the largest legal footprint so the gap contains a new two-row
  // filler. The next request must run FR again to split that new instance.
  f.dp->getFillerSetting()->setFollowOrder(false);
  ASSERT_NE(f.node(121), nullptr);
  Node target = *f.node(121);
  target.setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 18)));
  target.setType(Node::CELL);
  target.setWidth(DbuX{1});
  target.setHeight(DbuY{frt::kRowHeight});
  target.setPlaced(false);
  std::vector<CellChangeRecord> overlays{f.remove(121)};
  std::vector<CellChangeRecord> changes;
  ASSERT_TRUE(f.checker()->check(
      &target, GridX{6}, GridY{2}, target.getOrient(), changes, overlays));
  ASSERT_FALSE(changes.empty());
  auto transaction = changes;
  transaction.push_back(f.add("NEW_STD", 18, 6, 2 * frt::kRowHeight));
  f.createStdAdds(transaction);
  const auto before = f.snapshot();
  ASSERT_FALSE(f.dp->commit({f.remove(121), transaction.back()}));
  EXPECT_EQ(f.snapshot(), before);
  ASSERT_TRUE(f.dp->commit(transaction));
  EXPECT_EQ(f.node(121), nullptr);
  int fillerSites = 0;
  for (int row : {2, 3}) {
    for (int col : {6, 7}) {
      const auto* cell
          = f.dp->getGrid()->gridPixel(GridX{col}, GridY{row})->cell;
      ASSERT_NE(cell, nullptr);
      fillerSites += cell->isFiller();
    }
  }
  EXPECT_EQ(fillerSites, 3);
  f.consistent();
  Node* added = f.dp->getGrid()->gridPixel(GridX{7}, GridY{2})->cell;
  ASSERT_NE(added, nullptr);
  ASSERT_EQ(added->getHeight().v, 2 * frt::kRowHeight);
  const auto addedId = added->getDbInst();
  target = *added;
  target.setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 18)));
  target.setType(Node::CELL);
  target.setHeight(DbuY{frt::kRowHeight});
  target.setPlaced(false);
  const auto orientation = f.dp->getGrid()->getSiteOrientation(
      GridX{7},
      GridY{3},
      target.getMaster()->getPhysLibCell()->getTechSite()->getName());
  ASSERT_TRUE(orientation.has_value());
  auto* checker = f.checker();
  overlays = {f.remove(addedId.getIndexValue())};
  changes.clear();
  ASSERT_TRUE(checker->check(
      &target, GridX{7}, GridY{3}, *orientation, changes, overlays));
  ASSERT_FALSE(changes.empty());
  EXPECT_EQ(f.checker(), checker);
  transaction = changes;
  transaction.push_back(
      f.add("NEXT_STD", 18, 7, 3 * frt::kRowHeight, *orientation));
  f.createStdAdds(transaction);
  ASSERT_TRUE(f.dp->commit(transaction));
  EXPECT_EQ(f.dp->getNetwork()->getNode(addedId), nullptr);
  f.consistent();
}

TEST(DePlaceCommit, InvalidBatchesLeaveDatabaseNetworkAndGridUntouched)
{
  Fixture f;
  const auto before = f.snapshot();
  const auto good = f.add("NEW", 3, 18, 0);
  std::vector<std::vector<CellChangeRecord>> batches{
      {f.remove(103), good, f.add("I122", 3, 18, 2)},
      {f.remove(103), good, good},
      {f.remove(103), good, f.add("SAME_SITE", 3, 18, 0)},
      {f.remove(103), f.remove(103), good},
      {f.remove(103), f.add("BAD_MASTER", 9999, 18, 0)},
      {f.remove(103), good, f.add("OVERLAP", 3, 17, 0)},
      {f.remove(103), f.add("BAD_BOUND", 3, 20, 0)},
      {f.remove(103), f.add("HUGE", 3, std::numeric_limits<int>::max(), 0)},
      {f.remove(103), f.add("BAD_ROW", 3, 18, 1)}};
  auto stale = f.remove(122);
  stale.op_ = OpType::Replace;
  stale.orig_lib_cell_ = eLIB::LibCellID(0, 3);
  batches.push_back({f.remove(103), stale});
  auto unknown = f.remove(122);
  unknown.op_ = static_cast<OpType>(99);
  batches.push_back({f.remove(103), unknown});
  for (size_t i = 0; i < batches.size(); ++i) {
    SCOPED_TRACE(i);
    EXPECT_FALSE(f.dp->commit(batches[i]));
    EXPECT_EQ(f.snapshot(), before);
  }
}

TEST(DePlaceCommit, SwapMovesAndReorientsWithoutChangingIdentity)
{
  Fixture f;
  Node* original = f.node(103);
  auto swap = f.remove(103);
  swap.op_ = OpType::Replace;
  swap.new_lib_cell_ = eLIB::LibCellID(0, 4);
  swap.y_ = eUTL::UvDist(f.node(113)->getBottom().v);
  swap.orientation_ = f.node(113)->getOrient();
  ASSERT_TRUE(f.dp->commit({swap, f.remove(113)}));
  EXPECT_EQ(f.node(103), original);
  EXPECT_EQ(f.design->design()
                ->getHierMgr()
                ->getLeafCell(original->getDbInst())
                .getName(),
            "I103");
  EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{18}, GridY{0})->cell, nullptr);
  f.consistent();
}

TEST(DePlaceCommit, DeleteClearsPaddingBeforeDestroyingNode)
{
  Fixture f;
  Node* original = f.node(102);
  f.dp->setPadding(original->getDbInst(), 0, 1);
  f.dp->getGrid()->paintCellPadding(original);
  ASSERT_EQ(
      f.dp->getGrid()->gridPixel(GridX{18}, GridY{0})->padding_reserved_by,
      original);
  ASSERT_TRUE(f.dp->commit({f.remove(102)}));
  EXPECT_EQ(
      f.dp->getGrid()->gridPixel(GridX{18}, GridY{0})->padding_reserved_by,
      nullptr);
  EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{12}, GridY{0})->cell, nullptr);
  f.consistent();
}

TEST(DePlaceCommit, ExplicitNetworkIdsAdvanceTheAllocator)
{
  Fixture f;
  auto extra = std::make_unique<Node>();
  extra->setId(10000);
  f.dp->getNetwork()->addNode(std::move(extra));
  auto automatic = std::make_unique<Node>();
  automatic->setId(-1);
  f.dp->getNetwork()->addNode(std::move(automatic));
  ASSERT_NE(f.dp->getNetwork()->getNode(10001), nullptr);
  EXPECT_EQ(f.dp->getNetwork()->getNode(10001)->getId(), 10001);
  ASSERT_TRUE(f.dp->commit({f.remove(103), f.add("NEW", 3, 18, 0)}));
  const Node* added = f.dp->getGrid()->gridPixel(GridX{18}, GridY{0})->cell;
  ASSERT_NE(added, nullptr);
  EXPECT_GT(added->getId(), 10000);
  EXPECT_EQ(f.dp->getNetwork()->getNode(added->getDbInst()), added);
}

TEST(TestFillerRepairCommand, CommitsTargetOverlaysAndFillersThenRunsAgain)
{
  // DePlace::get has process lifetime; keep its backing design alive as long.
  static Fixture f(true);
  TestFillerRepairCmd command;
  std::string error;
  std::string output;
  const auto runCaptured = [&](const std::vector<std::string>& args) {
    ::testing::internal::CaptureStdout();
    const bool accepted = command.run(args, error);
    output = ::testing::internal::GetCapturedStdout();
    return accepted;
  };
  const auto section = [](const std::string& log, const char* phase) {
    const std::string marker = std::string("[test_filler_repair] ===== ") + phase + " =====";
    const auto begin = log.find(marker);
    EXPECT_NE(begin, std::string::npos) << phase;
    if (begin == std::string::npos) {
      return std::string{};
    }
    const auto end = log.find("\n[test_filler_repair] ===== ", begin + marker.size());
    return log.substr(begin, end == std::string::npos ? end : end - begin);
  };
  const auto readCount = [](const std::string& text, const char* field) {
    const auto begin = text.find(field);
    EXPECT_NE(begin, std::string::npos) << field;
    size_t value = 0;
    if (begin != std::string::npos) {
      std::istringstream number(text.substr(begin + std::string(field).size()));
      number >> value;
      EXPECT_FALSE(number.fail()) << field;
    }
    return value;
  };
  const auto occurrences = [](const std::string& text, const char* token) {
    size_t count = 0;
    for (size_t next = text.find(token); next != std::string::npos;
         next = text.find(token, next + std::string(token).size())) {
      ++count;
    }
    return count;
  };
  const auto expectCommittedOutput = [&](const char* stdOperation) {
    section(output, "INPUT OVERLAY (SIMULATION ONLY)");
    const auto fillers = section(output, "FINAL FILLER CHANGES");
    EXPECT_EQ(fillers.find("op="), std::string::npos);
    const auto transaction = section(output, "FINAL COMMIT TRANSACTION");
    const size_t records = readCount(transaction, "summary: records=");
    size_t operations = 0;
    for (const auto& [field, token] : {std::pair{" Delete=", "op=DELETE "},
                                     std::pair{" Add=", "op=ADD "},
                                     std::pair{" Replace=", "op=REPLACE "}}) {
      const size_t count = readCount(transaction, field);
      EXPECT_EQ(occurrences(transaction, token), count);
      operations += count;
    }
    EXPECT_EQ(operations, records);
    EXPECT_EQ(records, readCount(fillers, "summary: records=") + 1);
    EXPECT_EQ(occurrences(transaction, "kind=STD"), 1u);
    EXPECT_NE(transaction.find(stdOperation), std::string::npos);
    EXPECT_EQ(transaction.find("op=SWAP"), std::string::npos);
    EXPECT_EQ(transaction.find("swap"), std::string::npos);
    EXPECT_NE(output.find("STD REPLACE/DELETE: UDM unchanged; caller-owned"), std::string::npos);
    const auto result = section(output, "COMMIT RESULT");
    EXPECT_EQ(readCount(result, "committed: records="), records);
    return transaction;
  };
  struct PlacementOnlyChecker : DRCChecker
  {
    PlacementOnlyChecker(Grid* grid, eUNL::Design* design) : DRCChecker(grid, design) {}
    mutable int placements = 0;
    mutable int removals = 0;
    bool rejectFinal = false;
    bool check(const Node* cell, GridX, GridY, const eUTL::PhysOrientation&) const override
    {
      cell != nullptr ? ++placements : ++removals;
      return cell != nullptr && !rejectFinal;
    }
    bool check(const Node* cell, GridX x, GridY y, const eUTL::PhysOrientation& orient,
               std::vector<CellChangeRecord>&, std::vector<CellChangeRecord>&) const override
    {
      return check(cell, x, y, orient);
    }
  };
  auto validator = std::make_unique<PlacementOnlyChecker>(f.dp->getGrid(), f.design->design());
  auto* placementOnly = validator.get();
  f.dp->getPlacementDRC()->addChecker(DRCCheckerType::EdgeSpacing, std::move(validator));

  // A separate engine predicts the command's first Add without consuming its
  // serial. Seed a UDM-only collision to exercise cleanup of the new std cell.
  {
    const auto before = f.snapshot();
    const auto cellCount = f.design->desMgr()->cells_.size();
    Node target = *f.node(103);
    target.setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 18)));
    target.setType(Node::CELL);
    target.setWidth(DbuX{1});
    target.setPlaced(false);
    std::vector<CellChangeRecord> overlays{f.remove(103)};
    std::vector<CellChangeRecord> changes;
    ipl::ImplantLayerChecker probe(f.dp->getGrid(), f.design->design(), f.dp->getNetwork());
    ASSERT_TRUE(probe.check(
        &target, GridX{18}, GridY{0}, target.getOrient(), changes, overlays));
    const auto gap = std::find_if(changes.begin(), changes.end(), [](const auto& change) {
      return change.op_ == OpType::Add;
    });
    ASSERT_NE(gap, changes.end());
    EXPECT_EQ(f.snapshot(), before);
    const auto collisionId = eUNL::LeafCellID(0, 900);
    f.design->desMgr()->addCell(
        collisionId, &f.design->design()->getLibAcc().getPhysLibCell(gap->new_lib_cell_),
        0, 0, eUTL::PhysOrientationE::R0, eUNL::PhysObjStatus::UNKNOWN,
        std::get<std::string>(gap->cell_data_));
    ASSERT_EQ(f.dp->getNetwork()->getNode(collisionId), nullptr);
    EXPECT_FALSE(command.run({"-inst", "I103", "-master", "BUF1"}, error));
    auto& cells = f.design->desMgr()->cells_;
    const auto created = std::find_if(cells.begin(), cells.end(), [](const auto& entry) {
      return entry.second.name == "FR_TARGET_103_1";
    });
    ASSERT_NE(created, cells.end());
    EXPECT_FALSE(created->second.valid);
    EXPECT_EQ(created->second.master->getLibCellId(), eLIB::LibCellID(0, 18));
    EXPECT_EQ(f.dp->getNetwork()->getNode(created->first), nullptr);
    EXPECT_EQ(cells.size(), cellCount + 2);
    EXPECT_TRUE(cells.at(collisionId).valid);
    // Remove the deliberate collision and cleaned-up tombstone from the fixture;
    // the full snapshot must still match every original UDM, Network and Grid entry.
    cells.erase(created);
    cells.erase(collisionId);
    EXPECT_EQ(f.snapshot(), before);
    f.consistent();
  }

  const auto originalId = f.node(122)->getDbInst();
  ASSERT_TRUE(runCaptured({"-inst", "I122", "-master", "TH4"}));
  expectCommittedOutput("op=REPLACE kind=STD");
  ASSERT_NE(f.node(122), nullptr);
  EXPECT_EQ(f.node(122)->getDbInst(), originalId);
  EXPECT_EQ(f.node(122)->getMaster()->getDbMaster(), eLIB::LibCellID(0, 2));
  f.consistent();

  ASSERT_TRUE(runCaptured({"-inst", "I103", "-master", "BUF1"}));
  const auto insertionLog = expectCommittedOutput("op=ADD kind=STD");
  EXPECT_NE(insertionLog.find("op=DELETE kind=FILLER"), std::string::npos);
  EXPECT_EQ(f.node(103), nullptr);
  const Node* inserted = f.dp->getGrid()->gridPixel(GridX{18}, GridY{0})->cell;
  ASSERT_NE(inserted, nullptr);
  EXPECT_EQ(f.design->design()
                ->getHierMgr()
                ->getLeafCell(inserted->getDbInst())
                .getName(),
            "FR_TARGET_103_1");
  Node* gap = f.dp->getGrid()->gridPixel(GridX{19}, GridY{0})->cell;
  ASSERT_NE(gap, nullptr);
  ASSERT_TRUE(gap->isFiller());
  const std::string name = f.design->design()
                               ->getHierMgr()
                               ->getLeafCell(gap->getDbInst())
                               .getName();
  ASSERT_TRUE(command.run({"-inst", name, "-master", "BUF1"}, error));
  f.consistent();
  ASSERT_TRUE(
      command.run({"-inst", "I200 I201 I202", "-master", "TX5"}, error));
  for (int id : {200, 201, 202}) {
    EXPECT_EQ(f.node(id), nullptr);
  }
  ASSERT_TRUE(
      f.dp->getGrid()->gridPixel(GridX{17}, GridY{4})->cell->isFiller());
  f.consistent();
  Node* originalStd = f.node(122);
  ASSERT_TRUE(command.run({"-inst", "I123 I122", "-master", "TH5"}, error));
  EXPECT_EQ(f.node(122), originalStd);
  EXPECT_EQ(f.node(122)->getDbInst(), originalId);
  EXPECT_EQ(f.node(123), nullptr);
  EXPECT_EQ(f.node(122)->getMaster()->getDbMaster(), eLIB::LibCellID(0, 9));
  f.consistent();
  ASSERT_TRUE(command.run({"-inst", "I122", "-master", "BUF2"}, error));
  EXPECT_GT(placementOnly->placements, 0);
  EXPECT_EQ(placementOnly->removals, 0);
  EXPECT_EQ(f.node(122), originalStd);
  EXPECT_EQ(f.node(122)->getDbInst(), originalId);
  EXPECT_EQ(f.node(122)->getMaster()->getDbMaster(), eLIB::LibCellID(0, 16));
  f.consistent();
  const auto before = f.snapshot();
  const int checkedPlacements = placementOnly->placements;
  placementOnly->rejectFinal = true;
  EXPECT_FALSE(runCaptured({"-inst", "I122", "-master", "BUF2", "-diameter", "0"}));
  EXPECT_EQ(readCount(section(output, "COMMIT RESULT"), "committed: records="), 0u);
  EXPECT_EQ(output.find("[test_filler_repair] ===== FINAL COMMIT TRANSACTION ====="), std::string::npos);
  placementOnly->rejectFinal = false;
  EXPECT_GT(placementOnly->placements, checkedPlacements);
  EXPECT_EQ(placementOnly->removals, 0);
  EXPECT_EQ(f.snapshot(), before);
  EXPECT_FALSE(command.run({"-inst", "I103", "-master", "BUF1"}, error));
  EXPECT_EQ(f.snapshot(), before);
  EXPECT_FALSE(command.run({"-inst", "I122", "-master", "TL4D"}, error));
  EXPECT_EQ(f.snapshot(), before);
  EXPECT_FALSE(command.run({"-inst", "I122", "-master", "BUF2", "-diameter", "-1"}, error));
  EXPECT_EQ(f.snapshot(), before);

  // Removal mode accepts exactly one standard cell. Rejections must leave the
  // whole placement intact, including when a valid identifier precedes a bad one.
  for (const auto* instances : {"I121", "I110 I111", "I110 I110",
                                 "UNKNOWN", "I110 UNKNOWN"}) {
    SCOPED_TRACE(instances);
    EXPECT_FALSE(command.run({"-inst", instances}, error));
    EXPECT_EQ(f.snapshot(), before);
  }
  for (const char* master : {",", "BUF2 TH4", "UNKNOWN_MASTER"}) {
    EXPECT_FALSE(command.run({"-inst", "I110", "-master", master}, error));
    EXPECT_EQ(f.snapshot(), before);
  }
  f.node(110)->setFixed(true);
  EXPECT_FALSE(command.run({"-inst", "I110"}, error));
  f.node(110)->setFixed(false);
  EXPECT_EQ(f.snapshot(), before);
  Group group;
  f.node(110)->setGroup(&group);
  EXPECT_FALSE(command.run({"-inst", "I110"}, error));
  f.node(110)->setGroup(nullptr);
  EXPECT_EQ(f.snapshot(), before);
  const auto expectFilled = [&](int x, int row, int width, int height = 1) {
    for (int r = row; r < row + height; ++r) {
      for (int col = x; col < x + width; ++col) {
        const Node* filler = f.dp->getGrid()->gridPixel(GridX{col}, GridY{r})->cell;
        ASSERT_NE(filler, nullptr);
        EXPECT_TRUE(filler->isFiller());
        const auto orientation = f.dp->getGrid()->getSiteOrientation(
            f.dp->getGrid()->gridX(filler), f.dp->getGrid()->gridSnapDownY(filler),
            filler->getMaster()->getPhysLibCell()->getTechSite()->getName());
        ASSERT_TRUE(orientation.has_value());
        EXPECT_EQ(filler->getOrient(), *orientation);
      }
    }
    f.consistent();
  };
  const auto expectRefilled = [&](int id, int x, int row, int width, int height = 1) {
    EXPECT_EQ(f.node(id), nullptr);
    EXPECT_TRUE(f.design->desMgr()->getPhysCell(eUNL::LeafCellID(0, id)).isValid());
    expectFilled(x, row, width, height);
  };
  // Reuse the command after a populated -master option: omission must clear it.
  ASSERT_TRUE(command.run({"-inst", "I122", "-master", "BUF2"}, error));
  ASSERT_TRUE(runCaptured({"-inst", "I110"}));
  expectCommittedOutput("op=DELETE kind=STD");
  expectRefilled(110, 0, 1, 6);
  ASSERT_TRUE(command.run({"-inst", "I111", "-master", ""}, error));
  expectRefilled(111, 6, 1, 6);
  ASSERT_TRUE(command.run({"-inst", "I112", "-master", " \t\n "}, error));
  expectRefilled(112, 12, 1, 6);

  // Give one single-row std cell two adjacent single-row fillers above it.
  auto oneRow = f.remove(120);
  oneRow.op_ = OpType::Replace;
  oneRow.new_lib_cell_ = eLIB::LibCellID(0, 1);
  ASSERT_TRUE(f.dp->commit({oneRow, f.remove(130),
      f.add("REMOVE_PREP_R2", 3, 4, 2 * frt::kRowHeight),
      f.add("RESIZE_UPPER_LEFT", 3, 0, 3 * frt::kRowHeight,
            eUTL::PhysOrientationE::R0),
      f.add("RESIZE_UPPER_RIGHT", 3, 2, 3 * frt::kRowHeight,
            eUTL::PhysOrientationE::R0),
      f.add("REMOVE_PREP_R3", 3, 4, 3 * frt::kRowHeight,
            eUTL::PhysOrientationE::R0)}));
  expectFilled(0, 3, 4);
  const Node* const original = f.node(120);
  ASSERT_NE(original, nullptr);
  const auto oldId = original->getDbInst();
  const Node* const upperLeft = f.dp->getGrid()->gridPixel(GridX{0}, GridY{3})->cell;
  const Node* const upperRight = f.dp->getGrid()->gridPixel(GridX{2}, GridY{3})->cell;
  ASSERT_NE(upperLeft, nullptr);
  ASSERT_NE(upperRight, nullptr);
  ASSERT_NE(upperLeft, upperRight);
  const auto upperLeftId = upperLeft->getDbInst();
  const auto upperRightId = upperRight->getDbInst();
  const auto expectResize = [&](int rows, int master) {
    ASSERT_EQ(f.node(120), original);
    EXPECT_EQ(original->getDbInst(), oldId);
    EXPECT_EQ(original->getHeight().v, rows * frt::kRowHeight);
    EXPECT_EQ(original->getMaster()->getDbMaster(), eLIB::LibCellID(0, master));
    for (int row = 2; row < 2 + rows; ++row) {
      for (int x = 0; x < 4; ++x) {
        EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{x}, GridY{row})->cell, original);
      }
    }
    f.consistent();
  };
  ASSERT_TRUE(command.run({"-inst", "I120", "-master", "TL4D"}, error));
  expectResize(2, 12);
  EXPECT_EQ(f.dp->getNetwork()->getNode(upperLeftId), nullptr);
  EXPECT_EQ(f.dp->getNetwork()->getNode(upperRightId), nullptr);
  ASSERT_TRUE(runCaptured({"-inst", "I120", "-master", "TL4"}));
  EXPECT_EQ(output.find("REMOVAL PREPARATION"), std::string::npos);
  const auto resizeLog = expectCommittedOutput("op=REPLACE kind=STD");
  const auto result = section(output, "COMMIT RESULT");
  EXPECT_EQ(readCount(result, "committed: records="), readCount(resizeLog, "summary: records="));
  expectResize(1, 1);
  expectFilled(0, 3, 4);
  ASSERT_TRUE(command.run({"-inst", "I120", "-master", "TL4D", "-diameter", "0"}, error));
  expectResize(2, 12);
  ASSERT_TRUE(command.run({"-inst", "I120"}, error));
  expectRefilled(120, 0, 2, 4, 2);
  const auto afterRemovals = f.snapshot();
  EXPECT_FALSE(command.run({"-inst", "I120"}, error));
  EXPECT_EQ(f.snapshot(), afterRemovals);
}

TEST(DePlaceCommit, StdReplacementCommitsTheReturnedFillerSwap)
{
  Fixture f(false, 6);
  Node target = *f.node(122);
  target.setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 2)));
  target.setPlaced(false);
  std::vector<CellChangeRecord> overlays{f.remove(122)};
  std::vector<CellChangeRecord> changes;
  ASSERT_TRUE(f.checker()->check(
      &target, GridX{8}, GridY{2}, target.getOrient(), changes, overlays));
  ASSERT_EQ(changes.size(), 1u);
  ASSERT_EQ(changes.front().op_, OpType::Replace);
  const auto changedId = std::get<eUNL::LeafCellID>(changes.front().cell_data_);
  const auto newMaster = changes.front().new_lib_cell_;
  auto replacement = overlays.front();
  replacement.op_ = OpType::Replace;
  replacement.new_lib_cell_ = target.getMaster()->getDbMaster();
  changes.push_back(replacement);
  ASSERT_TRUE(f.dp->commit(changes));
  ASSERT_NE(f.dp->getNetwork()->getNode(changedId), nullptr);
  EXPECT_EQ(f.dp->getNetwork()->getNode(changedId)->getMaster()->getDbMaster(),
            newMaster);
  EXPECT_EQ(f.node(122)->getMaster()->getDbMaster(), eLIB::LibCellID(0, 2));
  f.consistent();
}

TEST(DePlaceCommit, DatabaseOnlyNameCollisionsAreRejectedBeforeDeletion)
{
  Fixture f;
  f.design->desMgr()->addCell(
      eUNL::LeafCellID(0, 900),
      &f.design->design()->getLibAcc().getPhysLibCell(3),
      0,
      0,
      eUTL::PhysOrientationE::R0,
      eUNL::PhysObjStatus::UNKNOWN,
      "UNPLACED");
  const auto before = f.snapshot();
  EXPECT_FALSE(f.dp->commit({f.remove(103), f.add("UNPLACED", 3, 18, 0)}));
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, IdExhaustionIsPreflightedForTheEntireBatch)
{
  Fixture f;
  auto& tombstone = f.design->desMgr()->addCell(
      eUNL::LeafCellID(0, std::numeric_limits<int>::max() - 1),
      &f.design->design()->getLibAcc().getPhysLibCell(3),
      0,
      0);
  tombstone.valid = false;
  const auto before = f.snapshot();
  EXPECT_FALSE(f.dp->commit(
      {f.remove(103), f.add("A", 10, 18, 0), f.add("B", 10, 19, 0)}));
  EXPECT_EQ(f.snapshot(), before);
}

TEST(DePlaceCommit, BlockedOrReservedFinalSitesAreNotOverwritten)
{
  Fixture f;
  Pixel* pixel = f.dp->getGrid()->gridPixel(GridX{19}, GridY{0});
  pixel->is_valid = false;
  auto before = f.snapshot();
  EXPECT_FALSE(f.dp->commit({f.remove(103), f.add("A", 3, 18, 0)}));
  EXPECT_EQ(f.snapshot(), before);
  pixel->is_valid = true;
  pixel->padding_reserved_by = f.node(102);
  before = f.snapshot();
  EXPECT_FALSE(f.dp->commit({f.remove(103), f.add("A", 3, 18, 0)}));
  EXPECT_EQ(f.snapshot(), before);
}

TEST(GridRuntimeGeometry, StdPixelsAndBoundaryFollowNodeAfterUdmBecomesStale)
{
  Fixture f;
  Node* node = f.node(122);
  ASSERT_NE(node, nullptr);
  Grid& grid = *f.dp->getGrid();
  const auto oldPhysical = f.design->desMgr()->getPhysCell(node->getDbInst());
  ASSERT_NE(oldPhysical.getPhysMaster().getLibCellId(), eLIB::LibCellID(0, 17));
  node->setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 17)));
  node->setWidth(DbuX{2});
  node->setHeight(DbuY{2 * frt::kRowHeight});
  node->setLeft(DbuX{12});
  node->setBottom(DbuY{frt::kRowHeight});
  node->setOrient(eUTL::PhysOrientationE::R0);
  f.dp->setPadding(node->getDbInst(), 1, 2);
  // Neither placement nor validity of the retained std PhysCell is authority.
  f.design->desMgr()->cells_.at(node->getDbInst()).valid = false;

  std::set<Pixel*> body;
  std::set<Pixel*> padding;
  grid.visitCellPixels(node, true, [&](Pixel* pixel, bool padded) {
    (padded ? padding : body).insert(pixel);
  });
  std::set<Pixel*> expectedBody;
  std::set<Pixel*> expectedPadding;
  for (int row : {1, 2}) {
    for (int col = 11; col < 16; ++col) {
      (col >= 12 && col < 14 ? expectedBody : expectedPadding)
          .insert(grid.gridPixel(GridX{col}, GridY{row}));
    }
  }
  EXPECT_EQ(body, expectedBody);
  EXPECT_EQ(padding, expectedPadding);

  std::set<std::tuple<int, int, int>> boundary;
  grid.visitCellBoundaryPixels(*node, [&](Pixel*, int edge, GridX x, GridY y) {
    boundary.emplace(x.v, y.v, edge);
  });
  const std::set<std::tuple<int, int, int>> expectedBoundary{
      {12, 1, 1}, {13, 1, 1}, {12, 2, 2}, {13, 2, 2},
      {12, 1, 3}, {12, 2, 3}, {13, 1, 4}, {13, 2, 4}};
  EXPECT_EQ(boundary, expectedBoundary);
}

TEST(GridRuntimeGeometry, LibraryOverlapRectUsesLiveNodeOriginExactlyOnce)
{
  Fixture f;
  Node* node = f.node(122);
  Grid& grid = *f.dp->getGrid();
  auto& tech = const_cast<eLIB::TechLib&>(f.design->desMgr()->getTopTech());
  constexpr int overlapLayer = 100;
  tech.addLayer("GRID_TEST_OVERLAP", false, overlapLayer).is_overlap_ = true;
  auto& physical = const_cast<eLIB::PhysLibCell&>(
      f.design->design()->getLibAcc().getPhysLibCell(9));
  physical.obs_.emplace_back();
  physical.obs_.back().shapes_[eLIB::TechLayerRelativeID(overlapLayer)].emplace_back(
      eLIB::TechShape::RECT,
      eUTL::Rect(eUTL::UvDist(1), eUTL::UvDist(0),
                  eUTL::UvDist(3), eUTL::UvDist(frt::kRowHeight)));
  node->setMaster(f.dp->getNetwork()->getMaster(eLIB::LibCellID(0, 9)));
  node->setWidth(DbuX{5});
  node->setHeight(DbuY{frt::kRowHeight});
  node->setLeft(DbuX{12});
  node->setBottom(DbuY{frt::kRowHeight});
  node->setOrient(eUTL::PhysOrientationE::R0);
  f.design->desMgr()->cells_.at(node->getDbInst()).valid = false;

  std::set<Pixel*> visited;
  grid.visitCellPixels(node, false, [&](Pixel* pixel, bool padded) {
    EXPECT_FALSE(padded);
    visited.insert(pixel);
  });
  const std::set<Pixel*> expected{
      grid.gridPixel(GridX{13}, GridY{1}), grid.gridPixel(GridX{14}, GridY{1})};
  EXPECT_EQ(visited, expected);
  std::set<std::tuple<int, int, int>> boundary;
  grid.visitCellBoundaryPixels(*node, [&](Pixel*, int edge, GridX x, GridY y) {
    boundary.emplace(x.v, y.v, edge);
  });
  const std::set<std::tuple<int, int, int>> expectedBoundary{
      {13, 1, 1}, {14, 1, 1}, {13, 1, 2}, {14, 1, 2},
      {13, 1, 3}, {14, 1, 4}};
  EXPECT_EQ(boundary, expectedBoundary);
}
}  // namespace
