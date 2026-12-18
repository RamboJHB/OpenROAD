// Filler policy integration: real engine/checker/DePlace over a local UDM DB.
#include <PlacementDRC.h>
#include <dpl2/DePlace.h>
#include <drc/ImplantLayerChecker.h>
#include <fake_udm.h>
#include <fillerRepair/FillerRepairEngine.h>
#include <gtest/gtest.h>
#include <infrastructure/Grid.h>
#include <infrastructure/Padding.h>
#include <infrastructure/fillerSetting.h>
#include <infrastructure/network.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace dpl2;

struct FillerRect
{
  int x;
  int row;
  int width;
  int height = 1;
};

std::string fillerName(int width, int height)
{
  return "F" + std::to_string(width) + (height == 2 ? "D" : "");
}

struct OptionFixture
{
  static constexpr int kRows = 5;
  static constexpr int kCols = 30;
  static constexpr int kHeight = 8;
  fake_udm::DesignDb db;
  std::unique_ptr<DePlace> dp;
  std::shared_ptr<Padding> padding = std::make_shared<Padding>();
  std::vector<eUNL::LeafCellID> fillerIds;
  std::unique_ptr<ipl::ImplantLayerChecker> checker;
  std::unique_ptr<fillerRepair::FillerRepairEngine> engine;
  int siteWidth;

  OptionFixture(const std::string& pattern,
                const std::vector<FillerRect>& fillers,
                std::string candidates = "F2 F1",
                bool followOrder = true,
                int widthDbu = 5,
                const std::string& dontUseMasters = "")
      : siteWidth(widthDbu)
  {
    db.coreSite.name_ = "CORE";
    db.coreSite.width_ = eUTL::UvDist(siteWidth);
    db.coreSite.height_ = eUTL::UvDist(kHeight);
    db.tech().addLayer("VTL_N", true, 0, siteWidth, siteWidth);
    db.tech().addLayer("VTL_P", true, 1, siteWidth, siteWidth);
    const auto addMaster = [&](const std::string& name,
                               int id,
                               int width,
                               int height,
                               bool filler) {
      auto& master
          = db.addMaster(name, id, width * siteWidth, height * kHeight, filler);
      for (int row = 0; row < height; ++row) {
        const int bottomLayer = (row + height - 1) % 2;
        fake_udm::DesignDb::addShape(
            master, bottomLayer, row * kHeight, row * kHeight + kHeight / 2);
        fake_udm::DesignDb::addShape(master,
                                     1 - bottomLayer,
                                     row * kHeight + kHeight / 2,
                                     (row + 1) * kHeight);
      }
    };
    for (int width : {1, 2, 3, 4, 6}) {
      for (int height : {1, 2}) {
        addMaster(fillerName(width, height),
                  100 + width * 10 + height,
                  width,
                  height,
                  true);
      }
    }
    for (int width : {1, 2, 3}) {
      addMaster("S" + std::to_string(width), 1000 + width, width, 1, false);
    }
    auto& library = db.design.getLibAcc();
    std::istringstream excluded(dontUseMasters);
    for (std::string name; excluded >> name;) {
      library.lib_cells_.at(library.findModule(name).getIndexValue()).dont_use_ = true;
    }
    for (int row = 0; row < kRows; ++row) {
      auto& physicalRow = db.desMgr().addRow(
          0, row * kHeight, siteWidth, kHeight, kCols * siteWidth);
      physicalRow.site_.name_ = "CORE";
      physicalRow.orient_ = orientation(row);
    }
    int id = 100;
    std::set<std::pair<int, int>> occupied;
    for (const auto& filler : fillers) {
      const std::string name = fillerName(filler.width, filler.height);
      candidates
          += " " + name;  // deleted/unchanged filler masters are configured too
      const eUNL::LeafCellID cellId(0, id++);
      fillerIds.push_back(cellId);
      db.desMgr().addCell(cellId,
                          &master(name),
                          filler.x * siteWidth,
                          filler.row * kHeight,
                          orientation(filler.row),
                          eUNL::PhysObjStatus::PLACED,
                          "OLD_" + std::to_string(id));
      for (int row = filler.row; row < filler.row + filler.height; ++row) {
        for (int col = filler.x; col < filler.x + filler.width; ++col) {
          if (!occupied.emplace(row, col).second) {
            throw std::logic_error("overlapping fixture fillers");
          }
        }
      }
    }
    for (int row = 0; row < kRows; ++row) {
      for (int col = 0; col < kCols; ++col) {
        if (occupied.count({row, col}) == 0) {
          const eUNL::LeafCellID cellId(0, id++);
          db.desMgr().addCell(cellId,
                              &master("S1"),
                              col * siteWidth,
                              row * kHeight,
                              orientation(row),
                              eUNL::PhysObjStatus::PLACED,
                              "STD_" + std::to_string(id));
        }
      }
    }
    db.activate();
    dp = std::make_unique<DePlace>(&db.desMgr());
    auto* setting = dp->getFillerSetting();
    setting->addFillerCell(candidates);
    setting->addAvoidPattern(pattern);
    setting->setFollowOrder(followOrder);
    const eUTL::Rect core(eUTL::UvDist(0),
                          eUTL::UvDist(0),
                          eUTL::UvDist(kCols * siteWidth),
                          eUTL::UvDist(kRows * kHeight));
    padding->setDesginManager(&db.desMgr());
    dp->getGrid()->setCore(core);
    dp->getGrid()->examineRows(&db.desMgr());
    dp->getGrid()->initGrid(&db.desMgr(), padding, 100, 100);
    dp->getNetwork()->setCore(core);
    const EdgeTypeTable edges;
    for (const auto& lib : db.design.getLibAcc().getLibCellIter(true, false)) {
      dp->getNetwork()->addMaster(
          db.design.getLibAcc().getPhysLibCell(lib.getId()),
          *setting,
          dp->getGrid(),
          &edges);
    }
    for (const auto& [cellId, data] : db.desMgr().cells_) {
      (void) data;
      dp->getNetwork()->addNode(cellId, &db.desMgr());
      dp->getGrid()->paintPixel(dp->getNetwork()->getNode(cellId));
    }
    checker = std::make_unique<ipl::ImplantLayerChecker>(
        dp->getGrid(), &db.design, dp->getNetwork());
    engine = std::make_unique<fillerRepair::FillerRepairEngine>(*checker);
  }

  static eUTL::PhysOrientation orientation(int row)
  {
    return row % 2 == 0 ? eUTL::PhysOrientationE::MX
                        : eUTL::PhysOrientationE::R0;
  }
  const eLIB::PhysLibCell& master(const std::string& name)
  {
    const auto& library = db.design.getLibAcc();
    return library.getPhysLibCell(
        library.getLibCell(library.findModule(name))->getId());
  }
  std::string snapshot()
  {
    std::ostringstream out;
    for (const auto& [id, data] : db.desMgr().cells_) {
      const Node* node = dp->getNetwork()->getNode(id);
      out << id.getIndexValue() << ',' << data.valid << ',' << data.name << ','
          << data.master->getLibCellId().getIndexValue() << ','
          << data.origin.getX().getStorage() << ','
          << data.origin.getY().getStorage() << ','
          << static_cast<int>(data.orient.getValue()) << ',' << node << ';';
    }
    for (GridY row{0}; row < dp->getGrid()->getRowCount(); ++row) {
      for (GridX col{0}; col < dp->getGrid()->getRowSiteCount(); ++col) {
        const Pixel* pixel = dp->getGrid()->gridPixel(col, row);
        out << pixel->cell << ',' << pixel->padding_reserved_by << ';';
      }
    }
    return out.str();
  }
  fillerRepair::RepairOutcome repair(int deleted, int x, int row, int width = 1)
  {
    const Node* old = dp->getNetwork()->getNode(fillerIds.at(deleted));
    Node temporary = *old;
    temporary.setMaster(dp->getNetwork()->getMaster(
        master("S" + std::to_string(width)).getLibCellId()));
    temporary.setType(Node::CELL);
    temporary.setWidth(DbuX{width * siteWidth});
    temporary.setHeight(DbuY{kHeight});
    temporary.setPlaced(false);
    const auto oldMaster = old->getMaster()->getDbMaster();
    const ipl::CheckRequest request{&temporary,
                                    GridX{x},
                                    GridY{row},
                                    orientation(row),
                                    {{OpType::Delete,
                                      old->getDbInst(),
                                      eUTL::UvDist(old->getLeft().v),
                                      eUTL::UvDist(old->getBottom().v),
                                      oldMaster,
                                      oldMaster,
                                      old->getOrient()}}};
    EXPECT_TRUE(engine->isReady());
    const std::string before = snapshot();
    const auto result = engine->repair(request);
    EXPECT_EQ(snapshot(), before);
    if (result.hasSolution) {
      ipl::FillerChanges additionsAndReplacements;
      std::copy_if(result.changes.begin(), result.changes.end(),
          std::back_inserter(additionsAndReplacements), [](const auto& change) {
            return change.op_ != OpType::Delete;
          });
      const auto checked = checker->checkPlaceWithOverlays(
          request,
          eUTL::Rect(eUTL::UvDist(0),
                     eUTL::UvDist(0),
                     eUTL::UvDist(kCols * siteWidth),
                     eUTL::UvDist(kRows * kHeight - 1)),
          {additionsAndReplacements});
      EXPECT_EQ(checked.size(), 1u);
      if (!checked.empty()) {
        EXPECT_TRUE(checked.front().isLegal);
      }
    } else {
      EXPECT_TRUE(result.changes.empty());
    }
    return result;
  }
  std::vector<int> addWidths(const fillerRepair::RepairOutcome& result)
  {
    std::vector<int> widths;
    for (const auto& change : result.changes) {
      if (change.op_ == OpType::Add) {
        widths.push_back(db.design.getLibAcc()
                             .getPhysLibCell(change.new_lib_cell_)
                             .getWidth()
                             .getStorage()
                         / siteWidth);
      }
    }
    return widths;
  }
};

TEST(FillerSetting, SkipsDontUseMastersAndPreservesConfiguredOrder)
{
  fake_udm::DesignDb db;
  const auto& first = db.addMaster("F1", 1, 5, 8, true);
  const auto& excluded = db.addMaster("F2", 2, 10, 8, true);
  const auto& third = db.addMaster("F3", 3, 15, 8, true);
  auto& libCell = db.design.getLibAcc().lib_cells_.at(2);
  EXPECT_FALSE(libCell.getDontUse());
  libCell.dont_use_ = true;
  EXPECT_TRUE(libCell.getDontUse());

  fillerSetting setting(&db.design);
  setting.addFillerCell("F2 F2");
  EXPECT_TRUE(setting.getFillerCells().empty());
  EXPECT_TRUE(setting.getFillerPhysCells().empty());
  setting.addFillerCell("F2 F3 F1 F3 F2");
  setting.addFillerCell("F1 F2 F3");
  EXPECT_EQ(setting.getFillerCells(),
            (std::vector<eLIB::LibCellID>{third.getLibCellId(), first.getLibCellId()}));
  EXPECT_EQ(setting.getFillerPhysCells(), (std::vector<const eLIB::PhysLibCell*>{&third, &first}));
  EXPECT_FALSE(setting.isFillerCell(excluded.getLibCellId()));
}

TEST(FillerSetting, RetileUsesAllowedMastersWhenPreferredMasterIsDontUse)
{
  OptionFixture f("", {{10, 2, 6}, {20, 2, 1}}, "F1 F2", true, 5, "F1");
  const Node* excluded = f.dp->getNetwork()->getNode(f.fillerIds.at(1));
  ASSERT_NE(excluded, nullptr);
  EXPECT_FALSE(excluded->isFiller());
  EXPECT_FALSE(f.dp->getFillerSetting()->isFillerCell(f.master("F1").getLibCellId()));
  const auto result = f.repair(0, 12, 2, 2);
  ASSERT_TRUE(result.hasSolution);
  EXPECT_EQ(f.addWidths(result), (std::vector<int>{2, 2}));
  EXPECT_EQ(f.dp->getGrid()->gridPixel(GridX{20}, GridY{2})->cell, excluded);
}

TEST(FillerAvoidPattern,
     ParsesAbsoluteSymmetricWidthsAndRejectsMalformedInputAtomically)
{
  fillerSetting setting(nullptr);
  setting.addAvoidPattern("1:2 3:3");
  EXPECT_TRUE(setting.needAvoidAbut({1, 2}));
  EXPECT_TRUE(setting.needAvoidAbut({2, 1}));
  EXPECT_TRUE(setting.needAvoidAbut({3, 3}));
  EXPECT_FALSE(setting.needAvoidAbut({2, 4}));
  const auto before = setting.getAvoidPattern();
  for (const auto* invalid : {"1",
                              "1:",
                              ":2",
                              "1:2:3",
                              "1:2x",
                              "-1:2",
                              "0:2",
                              "+1:2",
                              "1.5:2",
                              "2147483648:2"}) {
    SCOPED_TRACE(invalid);
    EXPECT_THROW(setting.addAvoidPattern(std::string("4:5 ") + invalid),
                 std::invalid_argument);
    EXPECT_EQ(setting.getAvoidPattern(), before);
  }
  EXPECT_NO_THROW(setting.addAvoidPattern("  \t"));
  EXPECT_EQ(setting.getAvoidPattern(), before);
}

TEST(FillerAvoidPattern, AddedFillersCheckBothExistingSideNeighboursInSiteUnits)
{
  for (const auto* pattern : {"1:2", "2:1"}) {
    for (bool left : {true, false}) {
      OptionFixture f(pattern, {{10, 2, 4}, {left ? 8 : 14, 2, 2}});
      EXPECT_FALSE(f.repair(0, left ? 11 : 10, 2, 3).hasSolution);
    }
  }
  OptionFixture dbuNotSites("5:10", {{10, 2, 4}, {8, 2, 2}});
  EXPECT_TRUE(dbuNotSites.repair(0, 11, 2, 3).hasSolution);
}

TEST(FillerAvoidPattern, OneToTwoDoesNotForbidTwoToFour)
{
  OptionFixture allowed("1:2", {{10, 2, 3}, {6, 2, 4}}, "F2");
  const auto result = allowed.repair(0, 12, 2);
  ASSERT_TRUE(result.hasSolution);
  EXPECT_EQ(allowed.addWidths(result), (std::vector<int>{2}));
  OptionFixture forbidden("2:4", {{10, 2, 3}, {6, 2, 4}}, "F2");
  EXPECT_FALSE(forbidden.repair(0, 12, 2).hasSolution);
}

TEST(FillerAvoidPattern,
     NewNeighboursBacktrackToAValidTilingInEitherOrderingMode)
{
  for (bool followOrder : {true, false}) {
    OptionFixture f("1:2", {{10, 2, 4}}, "F2 F1", followOrder);
    const auto result = f.repair(0, 10, 2);
    ASSERT_TRUE(result.hasSolution);
    EXPECT_EQ(f.addWidths(result), (std::vector<int>{1, 1, 1}));
  }
  OptionFixture impossible("1:2 1:1", {{10, 2, 4}});
  EXPECT_FALSE(impossible.repair(0, 10, 2).hasSolution);
}

TEST(FillerAvoidPattern,
     SameWidthPatternStillAllowsMixedWidthsAndStdCellAbutment)
{
  OptionFixture f("1:1", {{10, 2, 4}}, "F1 F2");
  const auto result = f.repair(0, 10, 2);
  ASSERT_TRUE(result.hasSolution);
  EXPECT_EQ(f.addWidths(result), (std::vector<int>{1, 2}));
}

TEST(FillerAvoidPattern,
     DeletedNeighboursAndVerticalOrCornerContactsDoNotParticipate)
{
  for (int neighbourX : {11, 12}) {
    OptionFixture f("1:2", {{10, 0, 2}, {neighbourX, 1, 2}});
    const auto result = f.repair(0, 10, 0);
    ASSERT_TRUE(result.hasSolution);
    EXPECT_EQ(f.addWidths(result), (std::vector<int>{1}));
  }
}

TEST(FillerAvoidPattern, TwoRowAddsCheckEveryRowOfTheirSideBoundary)
{
  OptionFixture f("1:2", {{10, 0, 2, 2}, {12, 1, 2}}, "F1D F2 F1");
  const auto result = f.repair(0, 10, 0);
  ASSERT_TRUE(result.hasSolution);
  EXPECT_EQ(f.addWidths(result), (std::vector<int>{1, 2}));
  for (const auto& change : result.changes) {
    if (change.op_ == OpType::Delete) {
      continue;
    }
    EXPECT_EQ(f.db.design.getLibAcc()
                  .getPhysLibCell(change.new_lib_cell_)
                  .getHeight()
                  .getStorage(),
              OptionFixture::kHeight);
  }
  OptionFixture impossible("1:2", {{10, 0, 2, 2}, {12, 0, 2}}, "F1D F2 F1");
  EXPECT_FALSE(impossible.repair(0, 10, 0).hasSolution);
}

TEST(FillerAvoidPattern, MixedHeightAddsCheckTheirSharedRow)
{
  OptionFixture unrestricted("", {{10, 0, 3, 2}}, "F1D F2 F1");
  const auto seed = unrestricted.repair(0, 10, 0, 2);
  ASSERT_TRUE(seed.hasSolution);
  EXPECT_EQ(unrestricted.addWidths(seed), (std::vector<int>{1, 2}));
  const auto seedAdd = std::find_if(seed.changes.begin(), seed.changes.end(), [](const auto& change) {
    return change.op_ == OpType::Add;
  });
  ASSERT_NE(seedAdd, seed.changes.end());
  EXPECT_EQ(unrestricted.db.design.getLibAcc()
                .getPhysLibCell(seedAdd->new_lib_cell_)
                .getHeight()
                .getStorage(),
            2 * OptionFixture::kHeight);

  OptionFixture constrained("1:2", {{10, 0, 3, 2}}, "F1D F2 F1");
  const auto result = constrained.repair(0, 10, 0, 2);
  ASSERT_TRUE(result.hasSolution);
  EXPECT_EQ(constrained.addWidths(result), (std::vector<int>{1, 1, 1}));
}

TEST(FillerAvoidPattern, ReusedEngineReadsChangedNeighbourWidthAfterCommit)
{
  OptionFixture f("1:2", {{10, 0, 2}, {12, 0, 2}});
  EXPECT_FALSE(f.repair(0, 10, 0).hasSolution);
  Node* neighbour = f.dp->getNetwork()->getNode(f.fillerIds.at(1));
  f.db.desMgr().addCell(eUNL::LeafCellID(0, 10000), &f.master("S1"),
                        13 * f.siteWidth, 0, OptionFixture::orientation(0),
                        eUNL::PhysObjStatus::PLACED, "NEW_STD");
  ASSERT_TRUE(f.dp->commit({{OpType::Replace,
                             neighbour->getDbInst(),
                             eUTL::UvDist(12 * f.siteWidth),
                             eUTL::UvDist(0),
                             neighbour->getMaster()->getDbMaster(),
                             f.master("F1").getLibCellId(),
                             OptionFixture::orientation(0)},
                            {OpType::Add,
                             std::string("NEW_STD"),
                             eUTL::UvDist(13 * f.siteWidth),
                             eUTL::UvDist(0),
                             eLIB::LibCellID(),
                             f.master("S1").getLibCellId(),
                             OptionFixture::orientation(0)}}));
  const auto result = f.repair(0, 10, 0);
  ASSERT_TRUE(result.hasSolution);
  EXPECT_EQ(f.addWidths(result), (std::vector<int>{1}));
}

TEST(FillerAvoidPattern, ExactCoverDoesNotRetileExistingForbiddenPairs)
{
  OptionFixture f("1:2", {{12, 2, 2}, {8, 2, 1}, {9, 2, 2}});
  const auto result = f.repair(0, 12, 2, 2);
  ASSERT_TRUE(result.hasSolution);
  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_EQ(result.changes.front().op_, OpType::Delete);
  EXPECT_EQ(result.changes.front().cell_data_, CellData{f.fillerIds[0]});
}

TEST(FillerRetileCommit, GeneratedNameUsesTargetIdAndIgnoresUnrelatedNames)
{
  OptionFixture f("", {{10, 2, 2}});
  const auto record = [&](OpType op,
                          const Node* cell,
                          int x,
                          eLIB::LibCellID masterId) {
    return CellChangeRecord{op,
                            cell->getDbInst(),
                            eUTL::UvDist(x * f.siteWidth),
                            eUTL::UvDist(2 * OptionFixture::kHeight),
                            cell->getMaster()->getDbMaster(),
                            masterId,
                            cell->getOrient()};
  };
  const auto commitRepair = [&](const fillerRepair::RepairOutcome& repair,
                                const std::string& targetName) {
    ipl::FillerChanges changes{
        {OpType::Add,
         targetName,
         eUTL::UvDist(11 * f.siteWidth),
         eUTL::UvDist(2 * OptionFixture::kHeight),
         eLIB::LibCellID(),
         f.master("S1").getLibCellId(),
         OptionFixture::orientation(2)}};
    changes.insert(changes.end(), repair.changes.begin(), repair.changes.end());
    f.db.desMgr().addCell(eUNL::LeafCellID(0, targetName == "FIRST_TARGET" ? 10000 : 20000),
                          &f.master("S1"), 11 * f.siteWidth, 2 * OptionFixture::kHeight,
                          OptionFixture::orientation(2), eUNL::PhysObjStatus::PLACED, targetName);
    return f.dp->commit(changes);
  };
  const auto first = f.repair(0, 11, 2);
  ASSERT_TRUE(first.hasSolution);
  ASSERT_EQ(first.changes.size(), 2u);
  const auto firstAdd = std::find_if(first.changes.begin(), first.changes.end(), [](const auto& change) {
    return change.op_ == OpType::Add;
  });
  ASSERT_NE(firstAdd, first.changes.end());
  const std::string originalName
      = std::get<std::string>(firstAdd->cell_data_);
  const std::string namePrefix = "ECOFILLER_FILLER_REPAIR_2_10_W5_H1_0_C";
  EXPECT_EQ(originalName, namePrefix + std::to_string(f.dp->getNetwork()->getNode(f.fillerIds[0])->getId()) + "_F1");
  ASSERT_TRUE(commitRepair(first, "FIRST_TARGET"));

  auto* grid = f.dp->getGrid();
  Node* generated = grid->gridPixel(GridX{10}, GridY{2})->cell;
  Node* target = grid->gridPixel(GridX{11}, GridY{2})->cell;
  Node* movedStd = grid->gridPixel(GridX{20}, GridY{2})->cell;
  ASSERT_TRUE(generated->isFiller());
  ASSERT_TRUE(f.dp->commit(
      {record(OpType::Delete, target, 11, target->getMaster()->getDbMaster()),
       record(OpType::Replace, generated, 20, generated->getMaster()->getDbMaster()),
       record(OpType::Delete, movedStd, 20, movedStd->getMaster()->getDbMaster()),
       {OpType::Add, std::string("REOPENED_FILLER"), eUTL::UvDist(10 * f.siteWidth),
        eUTL::UvDist(2 * OptionFixture::kHeight), eLIB::LibCellID(),
        f.master("F2").getLibCellId(), OptionFixture::orientation(2)}}));
  const Node* reopened = grid->gridPixel(GridX{10}, GridY{2})->cell;
  ASSERT_NE(reopened, nullptr);
  f.fillerIds[0] = reopened->getDbInst();
  const auto second = f.repair(0, 11, 2);
  ASSERT_TRUE(second.hasSolution);
  ASSERT_EQ(second.changes.size(), 2u);
  const auto secondAdd = std::find_if(second.changes.begin(), second.changes.end(), [](const auto& change) {
    return change.op_ == OpType::Add;
  });
  ASSERT_NE(secondAdd, second.changes.end());
  const auto& secondName = std::get<std::string>(secondAdd->cell_data_);
  const auto base = namePrefix + std::to_string(reopened->getId()) + "_F";
  EXPECT_EQ(secondName, base + "2");
  EXPECT_NE(secondName, originalName);

  // Repair never scans UDM for names, even when an unrelated instance has the next name.
  const Node* other = grid->gridPixel(GridX{25}, GridY{2})->cell;
  auto& otherName = f.db.desMgr().cells_.at(other->getDbInst()).name;
  const auto savedName = otherName;
  otherName = base + "3";
  const auto repeated = f.repair(0, 11, 2);
  otherName = savedName;
  ASSERT_TRUE(repeated.hasSolution);
  ASSERT_EQ(repeated.changes.size(), 2u);
  const auto repeatedAdd = std::find_if(repeated.changes.begin(), repeated.changes.end(), [](const auto& change) {
    return change.op_ == OpType::Add;
  });
  ASSERT_NE(repeatedAdd, repeated.changes.end());
  EXPECT_EQ(std::get<std::string>(repeatedAdd->cell_data_), base + "3");
  EXPECT_NE(repeatedAdd->cell_data_, secondAdd->cell_data_);
  ASSERT_TRUE(commitRepair(second, "SECOND_TARGET"));
  EXPECT_NE(grid->gridPixel(GridX{10}, GridY{2})->cell, generated);
  EXPECT_EQ(grid->gridPixel(GridX{20}, GridY{2})->cell, generated);
}
}  // namespace
