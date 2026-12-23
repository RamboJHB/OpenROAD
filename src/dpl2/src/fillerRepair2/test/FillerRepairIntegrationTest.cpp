#include <drc/ImplantLayerChecker.h>
#include <drc/ImplantLayerCheckerHelper.h>
#include <fillerRepair/Debug.h>
#include <fillerRepair/FillerRepairEngine.h>
#include <gtest/gtest.h>
#include <infrastructure/Grid.h>
#include <infrastructure/fillerSetting.h>

#include <algorithm>
#include <array>
#include <initializer_list>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace dpl2::ipl {
namespace {

constexpr Dbu kSiteWidth = 10;
constexpr Dbu kRowHeight = 100;
constexpr Dbu kMinRule = 20;
constexpr RowId kRowCount = 5;
constexpr ColId kColCount = 20;
constexpr int kDefaultUtilization = 90;

constexpr InstanceId nodeId(RowId row, ColId col)
{
  return row * kColCount + col;
}

constexpr ColId occupiedColumns(int utilization)
{
  return kColCount * utilization / 100;
}

::Rect rect(Dbu xl, Dbu yl, Dbu xh, Dbu yh)
{
  return ::Rect(UvDist(xl), UvDist(yl), UvDist(xh), UvDist(yh));
}

MasterItem master(MasterId id,
                  LayerId nLayer,
                  bool filler,
                  Dbu width = kSiteWidth)
{
  MasterItem item;
  item.masterId = id;
  item.width = width;
  item.height = kRowHeight;
  item.siteHeight = kRowHeight;
  item.isFiller = filler;
  item.shapes = {{id, 2 * id, nLayer, rect(0, 0, width, kRowHeight / 2)},
                 {id,
                  2 * id + 1,
                  nLayer + 3,
                  rect(0, kRowHeight / 2, width, kRowHeight)}};
  item.rawShapes = item.shapes;
  return item;
}

MasterItem twoRowMaster(MasterId id, bool filler, Dbu width, LayerId nLayer = 0)
{
  MasterItem item;
  item.masterId = id;
  item.width = width;
  item.height = 2 * kRowHeight;
  item.siteHeight = kRowHeight;
  item.isFiller = filler;
  item.shapes = {
      {id, 4 * id, nLayer, rect(0, 0, width, kRowHeight / 2)},
      {id, 4 * id + 1, nLayer + 3, rect(0, kRowHeight / 2, width, kRowHeight)},
      {id, 4 * id + 2, nLayer + 3,
       rect(0, kRowHeight, width, 3 * kRowHeight / 2)},
      {id, 4 * id + 3, nLayer,
       rect(0, 3 * kRowHeight / 2, width, 2 * kRowHeight)}};
  item.rawShapes = item.shapes;
  return item;
}

CellChangeRecord deleteRecord(const Node& node)
{
  return {OpType::Delete,
          node.getDbInst(),
          UvDist(node.getLeft().v),
          UvDist(node.getBottom().v),
          node.getMaster()->getDbMaster(),
          node.getMaster()->getDbMaster(),
          node.getOrient()};
}

FillerChanges candidateChanges(const FillerChanges& transaction)
{
  FillerChanges changes;
  for (const auto& change : transaction) {
    if (change.op_ != OpType::Delete) {
      changes.push_back(change);
    }
  }
  return changes;
}

size_t countChanges(const FillerChanges& changes, OpType operation)
{
  return std::count_if(changes.begin(), changes.end(), [&](const auto& change) {
    return change.op_ == operation;
  });
}

bool hasDiagnostic(const CheckResult& result, const std::string& status)
{
  return std::any_of(result.diagnostics.begin(), result.diagnostics.end(),
                     [&status](const Diagnostic& diagnostic) {
                       return diagnostic.status == status;
                     });
}

bool sameChanges(const FillerChanges& left, const FillerChanges& right)
{
  if (left.size() != right.size()) {
    return false;
  }
  for (size_t index = 0; index < left.size(); ++index) {
    if (left[index].op_ != right[index].op_
        || left[index].cell_data_ != right[index].cell_data_
        || left[index].x_ != right[index].x_
        || left[index].y_ != right[index].y_
        || left[index].orig_lib_cell_ != right[index].orig_lib_cell_
        || left[index].new_lib_cell_ != right[index].new_lib_cell_
        || left[index].orientation_ != right[index].orientation_) {
      return false;
    }
  }
  return true;
}

struct FixtureStats
{
  int occupiedSites = 0;
  std::vector<int> cellsByRow;
};

FixtureStats fixtureStats(const ImplantInput& input)
{
  FixtureStats stats;
  stats.cellsByRow.resize(static_cast<size_t>(input.rowCount));
  std::vector<std::vector<bool>> occupied(
      static_cast<size_t>(input.rowCount),
      std::vector<bool>(static_cast<size_t>(input.colCount), false));
  for (const PlacedInst& placed : input.placedInsts) {
    const MasterItem& item
        = input.masters.at(static_cast<size_t>(placed.masterId));
    const int widthInSites
        = std::max(1, (item.width + input.siteWidth - 1) / input.siteWidth);
    const int heightInRows
        = std::max(1, (item.height + input.rowHeight - 1) / input.rowHeight);
    for (int row = placed.rowId; row < placed.rowId + heightInRows; ++row) {
      if (row < 0 || row >= input.rowCount) {
        continue;
      }
      ++stats.cellsByRow[static_cast<size_t>(row)];
      for (int col = placed.colId; col < placed.colId + widthInSites; ++col) {
        if (col >= 0 && col < input.colCount) {
          occupied[static_cast<size_t>(row)][static_cast<size_t>(col)] = true;
        }
      }
    }
  }
  for (const std::vector<bool>& row : occupied) {
    stats.occupiedSites
        += static_cast<int>(std::count(row.begin(), row.end(), true));
  }
  return stats;
}

void initializeFixture(ImplantLayerCheckerHelper& helper,
                       const ImplantInput& input,
                       int expectedUtilization)
{
  EXPECT_GE(input.rowCount, 5);
  const FixtureStats stats = fixtureStats(input);
  EXPECT_EQ(stats.cellsByRow.size(), static_cast<size_t>(input.rowCount));
  for (size_t row = 0; row < stats.cellsByRow.size(); ++row) {
    EXPECT_GE(stats.cellsByRow[row], 6) << "row " << row;
  }
  EXPECT_EQ(100 * stats.occupiedSites,
            expectedUtilization * input.rowCount * input.colCount);
  helper.initialize(input);
}

ImplantInput input(int utilization = kDefaultUtilization)
{
  ImplantInput data;
  data.layers = {{0, "F1_N", Layer::Vt::L, Layer::Polar::N},
                 {1, "F2_N", Layer::Vt::H, Layer::Polar::N},
                 {2, "F3_N", Layer::Vt::UL, Layer::Polar::N},
                 {3, "F1_P", Layer::Vt::L, Layer::Polar::P},
                 {4, "F2_P", Layer::Vt::H, Layer::Polar::P},
                 {5, "F3_P", Layer::Vt::UL, Layer::Polar::P}};
  int ruleId = 0;
  for (LayerId layer = 0; layer < 6; ++layer) {
    data.rules.emplace_back(ruleId++, RuleSource::Width, layer, kMinRule);
    data.rules.emplace_back(ruleId++, RuleSource::Spacing, layer, kMinRule);
  }
  data.masters = {master(0, 0, false),
                  master(1, 1, false),
                  master(2, 2, false),
                  master(3, 0, true),
                  master(4, 1, true),
                  master(5, 2, true)};
  const std::array<MasterId, 6> pattern{0, 3, 1, 4, 2, 5};
  const ColId cellCount = occupiedColumns(utilization);
  for (RowId row = 0; row < kRowCount; ++row) {
    for (ColId col = 0; col < cellCount; ++col) {
      const MasterId masterId
          = pattern[static_cast<size_t>(col % pattern.size())];
      data.placedInsts.push_back(
          {nodeId(row, col),
           masterId,
           row,
           col,
           row % 2 == 0 ? PhysOrientationE::R0 : PhysOrientationE::MX,
           masterId >= 3});
    }
  }
  data.rowCount = kRowCount;
  data.colCount = kColCount;
  data.basePolar = Layer::Polar::N;
  data.rowHeight = kRowHeight;
  data.siteWidth = kSiteWidth;
  data.fillerSetting.present = true;
  data.fillerSetting.fillerMasterIds = {3, 4, 5};
  return data;
}

ImplantInput multiDeleteInput(int utilization = kDefaultUtilization)
{
  ImplantInput data = input(utilization);
  data.masters.push_back(master(6, 0, false, 2 * kSiteWidth));
  for (PlacedInst& placed : data.placedInsts) {
    if (placed.rowId == 1 && placed.colId == 2) {
      placed.masterId = 4;
      placed.isFiller = true;
    } else if (placed.rowId == 1 && placed.colId == 4) {
      placed.masterId = 5;
      placed.isFiller = true;
    }
  }
  return data;
}

ImplantInput nonExactInput(int utilization,
                           bool includeUnitWidthFillers = true)
{
  ImplantInput data = input(utilization);
  data.rules.clear();  // isolate layout-transaction behavior from implant DRC
  data.masters.push_back(master(6, 0, true, 2 * kSiteWidth));
  data.masters.push_back(master(7, 0, false, 2 * kSiteWidth));
  data.placedInsts.erase(
      std::remove_if(data.placedInsts.begin(),
                     data.placedInsts.end(),
                     [](const PlacedInst& placed) {
                       return placed.rowId == 1
                              && (placed.colId == 3 || placed.colId == 4);
                     }),
      data.placedInsts.end());
  data.placedInsts.push_back(
      {nodeId(1, 3), 6, 1, 3, PhysOrientationE::MX, true});
  data.fillerSetting.fillerMasterIds
      = includeUnitWidthFillers ? std::vector<MasterId>{3, 4, 5, 6}
                                : std::vector<MasterId>{6};
  if (!includeUnitWidthFillers) {
    for (MasterId id = 3; id <= 5; ++id) {
      data.masters[static_cast<size_t>(id)].isFiller = false;
    }
    for (PlacedInst& placed : data.placedInsts) {
      if (placed.masterId >= 3 && placed.masterId <= 5) {
        placed.isFiller = false;
      }
    }
  }
  return data;
}

ImplantInput twoRowMultiDeleteInput(int utilization = kDefaultUtilization)
{
  ImplantInput data;
  data.layers = {{0, "F1_N", Layer::Vt::L, Layer::Polar::N},
                 {1, "unused_N_1", Layer::Vt::H, Layer::Polar::N},
                 {2, "unused_N_2", Layer::Vt::UL, Layer::Polar::N},
                 {3, "F1_P", Layer::Vt::L, Layer::Polar::P},
                 {4, "unused_P_1", Layer::Vt::H, Layer::Polar::P},
                 {5, "unused_P_2", Layer::Vt::UL, Layer::Polar::P}};
  data.rules = {{0, RuleSource::Width, 0, 2 * kSiteWidth},
                {1, RuleSource::Width, 3, 2 * kSiteWidth}};
  data.masters = {twoRowMaster(0, true, kSiteWidth),
                  twoRowMaster(1, false, 2 * kSiteWidth),
                  master(2, 0, false)};
  data.placedInsts = {{10, 0, 0, 2, PhysOrientationE::R0, true},
                      {11, 0, 0, 3, PhysOrientationE::R0, true}};
  InstanceId instance = 100;
  for (RowId row = 0; row < kRowCount; ++row) {
    for (ColId col = 0; col < occupiedColumns(utilization); ++col) {
      if (row <= 1 && (col == 2 || col == 3)) {
        continue;
      }
      data.placedInsts.push_back(
          {instance++,
           2,
           row,
           col,
           row % 2 == 0 ? PhysOrientationE::R0 : PhysOrientationE::MX,
           false});
    }
  }
  data.rowCount = kRowCount;
  data.colCount = kColCount;
  data.basePolar = Layer::Polar::N;
  data.rowHeight = kRowHeight;
  data.siteWidth = kSiteWidth;
  data.fillerSetting.present = true;
  data.fillerSetting.fillerMasterIds = {0};
  return data;
}

ImplantInput removalInput(int utilization, RowId row, int width, int height = 1)
{
  ImplantInput data = input(utilization);
  data.masters.push_back(height == 1
      ? master(6, 0, false, width * kSiteWidth)
      : twoRowMaster(6, false, width * kSiteWidth));
  data.placedInsts.erase(std::remove_if(data.placedInsts.begin(), data.placedInsts.end(),
      [=](const PlacedInst& placed) {
        return placed.rowId >= row && placed.rowId < row + height
            && placed.colId >= 4 && placed.colId < 4 + width;
      }), data.placedInsts.end());
  data.placedInsts.push_back({nodeId(row, 4), 6, row, 4,
      row % 2 == 0 ? PhysOrientationE::R0 : PhysOrientationE::MX, false});
  return data;
}

std::string placementSnapshot(const Grid& grid, const Network& network)
{
  std::ostringstream state;
  for (const auto& [id, item] : network.getMasters()) {
    state << id << ',' << item.get() << ',' << item->getDbMaster().getIndexValue()
          << ',' << item->isFiller() << ';';
  }
  for (const auto& [id, node] : network.getNodes()) {
    state << id << ',' << node.get() << ',' << node->getDbInst().getIndexValue()
          << ',' << node->getMaster() << ',' << node->getLeft().v << ','
          << node->getBottom().v << ',' << node->getWidth().v << ','
          << node->getHeight().v << ',' << static_cast<int>(node->getOrient().getValue())
          << ',' << static_cast<int>(node->getType()) << ',' << node->isPlaced()
          << ',' << node->isFixed() << ';';
  }
  for (GridY row{0}; row < grid.getRowCount(); ++row) {
    for (GridX col{0}; col < grid.getRowSiteCount(); ++col) {
      const Pixel* pixel = grid.gridPixel(col, row);
      state << pixel->cell << ',' << pixel->padding_reserved_by << ',' << pixel->group
            << ',' << pixel->util << ',' << pixel->is_valid << ',' << pixel->is_hopeless
            << ',' << static_cast<unsigned>(pixel->blocked_layers) << ';';
    }
  }
  return state.str();
}

void expectRemovalTiling(const fillerRepair::RepairOutcome& outcome,
                         const CheckRequest& request, const Node& removed,
                         ImplantLayerChecker& checker)
{
  ASSERT_TRUE(outcome.hasSolution);
  ASSERT_FALSE(outcome.changes.empty());
  EXPECT_EQ(countChanges(outcome.changes, OpType::Delete), 0u);
  EXPECT_EQ(countChanges(outcome.changes, OpType::Replace), 0u);
  const Grid& grid = *checker.getGrid();
  Network& network = *checker.getNetwork();
  std::set<std::pair<int, int>> released;
  const auto oldFootprint = grid.gridCovering(&removed);
  for (GridY row = oldFootprint.ylo; row < oldFootprint.yhi; ++row) {
    for (GridX col = oldFootprint.xlo; col < oldFootprint.xhi; ++col) {
      released.emplace(row.v, col.v);
    }
  }
  std::set<std::string> names;
  for (const auto& change : outcome.changes) {
    ASSERT_EQ(change.op_, OpType::Add);
    ASSERT_TRUE(std::holds_alternative<std::string>(change.cell_data_));
    const auto& name = std::get<std::string>(change.cell_data_);
    EXPECT_FALSE(name.empty());
    EXPECT_TRUE(names.insert(name).second);
    const Master* added = network.getMaster(change.new_lib_cell_);
    ASSERT_NE(added, nullptr);
    ASSERT_TRUE(added->isFiller());
    const auto& item = checker.getMasterItems().at(added->getId());
    const int x = change.x_.getStorage() / kSiteWidth;
    const int y = change.y_.getStorage() / kRowHeight;
    EXPECT_EQ(change.x_.getStorage() % kSiteWidth, 0);
    EXPECT_EQ(change.y_.getStorage() % kRowHeight, 0);
    EXPECT_EQ(change.orientation_, y % 2 == 0 ? PhysOrientationE::R0 : PhysOrientationE::MX);
    for (int row = y; row < y + item.height / kRowHeight; ++row) {
      for (int col = x; col < x + item.width / kSiteWidth; ++col) {
        EXPECT_EQ(released.erase({row, col}), 1u) << "site (" << col << ',' << row << ')';
      }
    }
  }
  EXPECT_TRUE(released.empty());
  const auto checked = checker.checkPlaceWithOverlays(request,
      rect(0, 0, kColCount * kSiteWidth, kRowCount * kRowHeight - 1), {outcome.changes});
  ASSERT_EQ(checked.size(), 1u);
  EXPECT_TRUE(checked.front().isLegal);
}

struct OverlayProbeCase
{
  std::string name;
  int utilization;
  bool multiDelete;
  std::vector<InstanceId> overlayIds;
  MasterId targetMasterId;
  bool accepted;
  std::string diagnostic;
};

const std::vector<OverlayProbeCase>& overlayProbeCases()
{
  static const std::vector<OverlayProbeCase> cases{
      {"std_to_std_50_percent",
       50,
       false,
       {nodeId(1, 4)},
       0,
       true,
       ""},
      {"std_to_std_75_percent",
       75,
       false,
       {nodeId(1, 4)},
       0,
       true,
       ""},
      {"std_to_std_90_percent",
       90,
       false,
       {nodeId(1, 4)},
       0,
       true,
       ""},
      {"single_filler_to_std",
       90,
       false,
       {nodeId(1, 3)},
       1,
       true,
       ""},
      {"multiple_fillers_to_std",
       90,
       true,
       {nodeId(1, 3), nodeId(1, 4)},
       6,
       true,
       ""},
      {"std_to_filler_master",
       90,
       false,
       {nodeId(1, 4)},
       3,
       false,
       "target_master_is_filler"},
      {"mixed_overlay_missing_filler_coverage",
       90,
       true,
       {nodeId(1, 3), nodeId(1, 6)},
       6,
       false,
       "target_overlaps_unchanged_instance"}};
  return cases;
}

class FillerRepairOverlayProbeTest
    : public ::testing::TestWithParam<OverlayProbeCase>
{
};

TEST_P(FillerRepairOverlayProbeTest, BuildsTemporaryNodeAndCallsChecker)
{
  const OverlayProbeCase& testCase = GetParam();
  SCOPED_TRACE(testCase.name);

  ImplantLayerCheckerHelper helper;
  const ImplantInput fixture = testCase.multiDelete
                                   ? multiDeleteInput(testCase.utilization)
                                   : input(testCase.utilization);
  initializeFixture(helper, fixture, testCase.utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  Grid& grid = *helper.getGrid();
  Network& network = *helper.getNetwork();
  Master* targetMaster = network.getMaster(testCase.targetMasterId);
  ASSERT_NE(targetMaster, nullptr);
  const auto targetItem
      = checker.getMasterItems().find(testCase.targetMasterId);
  ASSERT_NE(targetItem, checker.getMasterItems().end());

  std::vector<Node*> overlays;
  int left = std::numeric_limits<int>::max();
  int bottom = std::numeric_limits<int>::max();
  for (const InstanceId id : testCase.overlayIds) {
    Node* node = network.getNode(id);
    ASSERT_NE(node, nullptr);
    ASSERT_NE(node->getMaster(), nullptr);
    overlays.push_back(node);
    left = std::min(left, node->getLeft().v);
    bottom = std::min(bottom, node->getBottom().v);
  }
  ASSERT_FALSE(overlays.empty());

  const GridX x = grid.gridX(DbuX{left});
  const GridY y = grid.gridSnapDownY(DbuY{bottom});
  const Pixel* origin = grid.gridPixel(x, y);
  ASSERT_NE(origin, nullptr);
  ASSERT_NE(origin->cell, nullptr);

  Node temporary;
  temporary.setId(origin->cell->getId());
  temporary.setDbInst(origin->cell->getDbInst());
  temporary.setMaster(targetMaster);
  temporary.setType(targetMaster->isFiller() ? Node::FILLER : Node::CELL);
  temporary.setWidth(DbuX{targetItem->second.width});
  temporary.setHeight(DbuY{targetItem->second.height});
  temporary.setLeft(DbuX{left});
  temporary.setBottom(DbuY{bottom});
  temporary.setOrient(overlays.front()->getOrient());
  temporary.setFixed(false);
  temporary.setPlaced(false);

  std::vector<CellChangeRecord> overlayChanges;
  std::vector<MasterId> originalMasters;
  overlayChanges.reserve(overlays.size());
  originalMasters.reserve(overlays.size());
  for (const Node* node : overlays) {
    overlayChanges.push_back(deleteRecord(*node));
    originalMasters.push_back(node->getMaster()->getId());
  }

  const CheckRequest request{
      &temporary, x, y, temporary.getOrient(), overlayChanges};
  const CheckResult direct = checker.checkDirect(request);
  if (!testCase.diagnostic.empty()) {
    EXPECT_TRUE(hasDiagnostic(direct, testCase.diagnostic));
  }

  FillerChanges changes;
  EXPECT_EQ(
      checker.check(
          &temporary, x, y, temporary.getOrient(), changes, overlayChanges),
      testCase.accepted);
  for (size_t index = 0; index < overlays.size(); ++index) {
    EXPECT_EQ(overlays[index]->getMaster()->getId(), originalMasters[index]);
  }
}

INSTANTIATE_TEST_SUITE_P(
    OverlayKinds,
    FillerRepairOverlayProbeTest,
    ::testing::ValuesIn(overlayProbeCases()),
    [](const ::testing::TestParamInfo<OverlayProbeCase>& info) {
      return info.param.name;
    });

void expectRepairLog(const std::string& log, std::initializer_list<std::string_view> fields)
{
  if (!fillerRepair::debugLoggingDefault()) {
    EXPECT_EQ(log.find("[fr]"), std::string::npos) << log;
    return;
  }
  for (const auto field : fields) {
    EXPECT_NE(log.find(field), std::string::npos) << "Missing " << field << '\n' << log;
  }
}

class FillerRepairIntegrationTest : public ::testing::TestWithParam<int>
{
};

TEST_P(FillerRepairIntegrationTest,
       CheckerRepairsTemporaryNodeWithoutMutation)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 4;
  constexpr ColId bridgeCol = 5;
  Network& network = *helper.getNetwork();
  Node* replaced = network.getNode(targetRow * kColCount + targetCol);
  Node* bridge = network.getNode(targetRow * kColCount + bridgeCol);
  ASSERT_NE(replaced, nullptr);
  ASSERT_NE(bridge, nullptr);
  ASSERT_NE(replaced->getMaster(), nullptr);
  ASSERT_NE(bridge->getMaster(), nullptr);
  const MasterId oldTargetMaster = replaced->getMaster()->getId();
  const MasterId oldBridgeMaster = bridge->getMaster()->getId();

  Node temporary;
  temporary.setId(replaced->getId());
  temporary.setDbInst(replaced->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(replaced->getWidth());
  temporary.setHeight(replaced->getHeight());
  temporary.setLeft(replaced->getLeft());
  temporary.setBottom(replaced->getBottom());
  temporary.setOrient(PhysOrientationE::MX);

  std::vector<CellChangeRecord> overlay{{OpType::Delete,
                                         replaced->getDbInst(),
                                         UvDist(replaced->getLeft().v),
                                         UvDist(replaced->getBottom().v),
                                         replaced->getMaster()->getDbMaster(),
                                         replaced->getMaster()->getDbMaster(),
                                         replaced->getOrient()}};
  FillerChanges changes;
  EXPECT_FALSE(checker.check(&temporary, GridX(targetCol), GridY(targetRow),
                             PhysOrientationE::MX));
  EXPECT_TRUE(changes.empty());
  ::testing::internal::CaptureStdout();
  const bool repaired = checker.check(&temporary,
                                      GridX(targetCol),
                                      GridY(targetRow),
                                      PhysOrientationE::MX,
                                      changes,
                                      overlay);
  const std::string repairLog = ::testing::internal::GetCapturedStdout();
  EXPECT_TRUE(repaired);
  ASSERT_EQ(changes.size(), 1U);
  EXPECT_EQ(changes.front().op_, OpType::Replace);
  EXPECT_EQ(std::get<LeafCellID>(changes.front().cell_data_),
            bridge->getDbInst());
  EXPECT_EQ(changes.front().new_lib_cell_, network.getMaster(3)->getDbMaster());
  expectRepairLog(repairLog, {"REPAIR SUCCESS", "Caller Delete overlay #1", "DELETE (caller input)",
                              "Returned repair change #1", "SWAP (Replace)", "old cell id", "old cell name",
                              "old master name", "old site width", "old orientation", "new master id",
                              "new master name", "new site width", "new orientation"});
  EXPECT_EQ(replaced->getMaster()->getId(), oldTargetMaster);
  EXPECT_EQ(bridge->getMaster()->getId(), oldBridgeMaster);
}

TEST_P(FillerRepairIntegrationTest,
       RequestCoordinatesOverrideTemporaryNodePlacement)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 4;
  Network& network = *helper.getNetwork();
  Node* replaced = network.getNode(nodeId(targetRow, targetCol));
  ASSERT_NE(replaced, nullptr);
  ASSERT_NE(replaced->getMaster(), nullptr);
  const MasterId originalMaster = replaced->getMaster()->getId();

  Node temporary;
  temporary.setId(replaced->getId());
  temporary.setDbInst(replaced->getDbInst());
  temporary.setMaster(replaced->getMaster());
  temporary.setType(Node::CELL);
  temporary.setWidth(replaced->getWidth());
  temporary.setHeight(replaced->getHeight());
  temporary.setLeft(DbuX{-1000});
  temporary.setBottom(DbuY{-1000});
  temporary.setOrient(PhysOrientationE::R0);

  const CheckRequest request{&temporary,
                             GridX{targetCol},
                             GridY{targetRow},
                             replaced->getOrient(),
                             {deleteRecord(*replaced)}};
  const CheckResult result = checker.checkDirect(request);

  EXPECT_TRUE(result.isLegal);
  EXPECT_TRUE(result.diagnostics.empty());
  EXPECT_EQ(replaced->getMaster()->getId(), originalMaster);
}

TEST(FillerRepairEditLimit, OnlyFullyContainedFillersMaySwapButAllParticipateInDrc)
{
  constexpr RowId row = 2;
  constexpr ColId targetCol = 4;
  // The std cell grows from [4,5) to [4,6), consuming the unit filler at 5.
  // Row 0 sets the original right edge at 9. Growing the box from [4,6)
  // would incorrectly allow the two-row HVT filler at [8,10) to swap.
  for (const ColId col : {7, 8, 9}) {
    SCOPED_TRACE(col);
    auto data = input();
    data.rules = {{0, RuleSource::Spacing, 1, 5 * kSiteWidth}};
    data.masters[1] = master(1, 1, false, 2 * kSiteWidth);
    data.masters[2] = master(2, 0, false, 2 * kSiteWidth);
    data.masters[3] = twoRowMaster(3, true, 2 * kSiteWidth);
    data.masters[4] = twoRowMaster(4, true, 2 * kSiteWidth, 1);
    std::erase_if(data.placedInsts, [col](const PlacedInst& p) {
      return (p.rowId == 0 && p.colId == 8)
             || (p.rowId == row && p.colId == col + 1)
             || (p.rowId == row + 1 && (p.colId == col || p.colId == col + 1));
    });
    for (auto& placed : data.placedInsts) {
      placed.masterId = placed.rowId == 0 && placed.colId == 7 ? 2 : 0;
      if (placed.rowId == row && placed.colId == targetCol + 1) {
        placed.masterId = 5;
      } else if (placed.rowId == row && placed.colId == col) {
        placed.masterId = 4;
      }
      placed.isFiller = data.masters[placed.masterId].isFiller;
    }
    ImplantLayerCheckerHelper helper;
    initializeFixture(helper, data, kDefaultUtilization);
    Grid& grid = *helper.getGrid();
    Network& network = *helper.getNetwork();
    ImplantLayerChecker checker(&grid, nullptr, &network);
    helper.initChecker(checker);
    const Node* old = network.getNode(nodeId(row, targetCol));
    const Node* consumed = network.getNode(nodeId(row, targetCol + 1));
    const Node* filler = network.getNode(nodeId(row, col));
    ASSERT_NE(old, nullptr);
    ASSERT_NE(consumed, nullptr);
    ASSERT_NE(filler, nullptr);
    ASSERT_EQ(grid.getBoundingBox(old->getBBox()).getXH(), UvDist(9 * kSiteWidth));
    Node target = *old;
    target.setMaster(network.getMaster(1));
    target.setWidth(DbuX{2 * kSiteWidth});
    const auto removed = deleteRecord(*consumed);
    const CheckRequest request{&target, GridX{targetCol}, GridY{row}, old->getOrient(), {removed, deleteRecord(*old)}};
    const auto before = placementSnapshot(grid, network);
    auto swap = deleteRecord(*filler);
    swap.op_ = OpType::Replace;
    swap.new_lib_cell_ = network.getMaster(3)->getDbMaster();
    const auto checked = checker.checkPlaceWithOverlays(
        request, rect(0, 0, kColCount * kSiteWidth, kRowCount * kRowHeight - 1), {{}, {swap}});
    ASSERT_EQ(checked.size(), 2u);
    ASSERT_FALSE(checked.front().isLegal);
    ASSERT_FALSE(checked.front().violations.empty());
    ASSERT_TRUE(checked.back().isLegal);

    const auto result = fillerRepair::FillerRepairEngine(checker).repair(request);
    if (col == 7) {
      EXPECT_TRUE(result.hasSolution);
      EXPECT_TRUE(sameChanges(result.changes, {removed, swap}));
    } else {
      EXPECT_FALSE(result.hasSolution);
      EXPECT_TRUE(result.changes.empty());
    }
    EXPECT_EQ(placementSnapshot(grid, network), before);
  }
}

TEST_P(FillerRepairIntegrationTest, FixedFillerCannotBeSwappedOrDeleted)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(utilization), utilization);
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(helper.getGrid(), nullptr, &network);
  helper.initChecker(checker);
  Node* replaced = network.getNode(nodeId(1, 4));
  Node* bridge = network.getNode(nodeId(1, 5));
  ASSERT_NE(replaced, nullptr);
  ASSERT_NE(bridge, nullptr);
  ASSERT_TRUE(bridge->isFiller());
  const Master* const originalMaster = bridge->getMaster();
  Node temporary;
  temporary.setId(replaced->getId());
  temporary.setDbInst(replaced->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(replaced->getWidth());
  temporary.setHeight(replaced->getHeight());

  const CheckRequest swapRequest{&temporary, GridX{4}, GridY{1},
                                 PhysOrientationE::MX, {deleteRecord(*replaced)}};
  fillerRepair::FillerRepairEngine engine(checker);
  const auto editable = engine.repair(swapRequest);
  ASSERT_TRUE(editable.hasSolution);
  ASSERT_EQ(editable.changes.size(), 1u);
  ASSERT_EQ(editable.changes.front().op_, OpType::Replace);
  ASSERT_EQ(editable.changes.front().cell_data_, CellData{bridge->getDbInst()});

  checker.setFillerRepairEnabled(true);
  for (const OpType operation : {OpType::Add, OpType::Replace}) {
    SCOPED_TRACE(static_cast<int>(operation));
    CheckRequest invalid = swapRequest;
    CellChangeRecord extra = editable.changes.front();
    extra.op_ = operation;
    if (operation == OpType::Add) {
      extra.cell_data_ = std::string("UNEXPECTED_FILLER");
      extra.orig_lib_cell_ = LibCellID();
    }
    invalid.overlayChanges.push_back(extra);
    const auto rejected = engine.repair(invalid);
    EXPECT_FALSE(rejected.hasSolution);
    EXPECT_TRUE(rejected.changes.empty());
    FillerChanges output{extra};
    EXPECT_FALSE(checker.check(&temporary, invalid.x, invalid.y, invalid.orientation,
                              output, invalid.overlayChanges));
    ASSERT_EQ(output.size(), 1u);
    EXPECT_EQ(output.front().cell_data_, extra.cell_data_);
    EXPECT_EQ(output.front().op_, extra.op_);
    EXPECT_EQ(bridge->getMaster(), originalMaster);
  }

  // The same engine reads live editability; the necessary VT bridge is fixed.
  bridge->setFixed(true);
  const auto blocked = engine.repair(swapRequest);
  EXPECT_FALSE(blocked.hasSolution);
  EXPECT_TRUE(blocked.changes.empty());
  const auto fixedSwap = checker.checkPlaceWithOverlays(
      swapRequest, rect(0, 0, kColCount * kSiteWidth, kRowCount * kRowHeight),
      {editable.changes});
  ASSERT_EQ(fixedSwap.size(), 1u);
  EXPECT_FALSE(fixedSwap.front().isLegal);
  EXPECT_TRUE(hasDiagnostic(fixedSwap.front(), "noneditable_filler_replace"));

  // Even a caller-specified Delete cannot remove the fixed filler.
  temporary.setId(bridge->getId());
  temporary.setDbInst(bridge->getDbInst());
  const CheckRequest deleteRequest{&temporary, GridX{5}, GridY{1},
                                    PhysOrientationE::MX, {deleteRecord(*bridge)}};
  const auto deleteBlocked = engine.repair(deleteRequest);
  EXPECT_FALSE(deleteBlocked.hasSolution);
  EXPECT_TRUE(deleteBlocked.changes.empty());
  const auto fixedDelete = checker.checkDirect(deleteRequest);
  EXPECT_FALSE(fixedDelete.isLegal);
  EXPECT_TRUE(hasDiagnostic(fixedDelete, "noneditable_filler_delete"));
  EXPECT_EQ(bridge->getMaster(), originalMaster);
  EXPECT_EQ(helper.getGrid()->gridPixel(GridX{5}, GridY{1})->cell, bridge);
  EXPECT_TRUE(bridge->isFiller());
}

TEST_P(FillerRepairIntegrationTest,
       MultipleFillerDeletesExactCoverAndNeverBecomeRepairCandidates)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, multiDeleteInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 3;
  Network& network = *helper.getNetwork();
  Node* leftDeleted = network.getNode(targetRow * kColCount + targetCol);
  Node* rightDeleted = network.getNode(targetRow * kColCount + targetCol + 1);
  ASSERT_NE(leftDeleted, nullptr);
  ASSERT_NE(rightDeleted, nullptr);

  Node temporary;
  temporary.setId(leftDeleted->getId());
  temporary.setDbInst(leftDeleted->getDbInst());
  temporary.setMaster(network.getMaster(6));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{targetCol * kSiteWidth});
  temporary.setBottom(DbuY{targetRow * kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);

  // Deliberately reverse caller order: the target anchor comes from geometry,
  // not overlayChanges.front().
  std::vector<CellChangeRecord> overlay{deleteRecord(*rightDeleted),
                                        deleteRecord(*leftDeleted)};
  std::vector<MasterId> oldMasters;
  for (const auto& [id, node] : network.getNodes()) {
    (void) id;
    oldMasters.push_back(node->getMaster()->getId());
  }
  const CheckRequest request{&temporary, GridX{targetCol}, GridY{targetRow}, PhysOrientationE::MX, overlay};
  const auto repaired = fillerRepair::FillerRepairEngine(checker).repair(request);
  ASSERT_TRUE(repaired.hasSolution);
  FillerChanges changes;
  ASSERT_TRUE(checker.check(&temporary, request.x, request.y, request.orientation, changes, overlay));
  EXPECT_TRUE(sameChanges(overlay, request.overlayChanges));
  EXPECT_TRUE(sameChanges(changes, repaired.changes));
  std::set<LeafCellID> pendingDeletes{leftDeleted->getDbInst(), rightDeleted->getDbInst()};
  for (const CellChangeRecord& change : changes) {
    const LeafCellID* id = std::get_if<LeafCellID>(&change.cell_data_);
    ASSERT_NE(id, nullptr);
    if (change.op_ == OpType::Delete) {
      EXPECT_EQ(pendingDeletes.erase(*id), 1u);
    } else {
      EXPECT_EQ(change.op_, OpType::Replace);
      EXPECT_NE(*id, leftDeleted->getDbInst());
      EXPECT_NE(*id, rightDeleted->getDbInst());
    }
  }
  EXPECT_TRUE(pendingDeletes.empty());

  constexpr size_t kWorkers = 8;
  std::array<bool, kWorkers> legal{};
  std::array<FillerChanges, kWorkers> concurrentChanges;
  std::vector<std::thread> workers;
  for (size_t worker = 0; worker < kWorkers; ++worker) {
    workers.emplace_back([&, worker]() {
      std::vector<CellChangeRecord> localOverlay = overlay;
      legal[worker] = checker.check(&temporary,
                                    GridX{targetCol},
                                    GridY{targetRow},
                                    PhysOrientationE::MX,
                                    concurrentChanges[worker],
                                    localOverlay);
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  for (size_t worker = 0; worker < kWorkers; ++worker) {
    EXPECT_TRUE(legal[worker]);
    EXPECT_TRUE(sameChanges(changes, concurrentChanges[worker]));
  }

  size_t index = 0;
  for (const auto& [id, node] : network.getNodes()) {
    (void) id;
    EXPECT_EQ(node->getMaster()->getId(), oldMasters[index++]);
  }
}

TEST_P(FillerRepairIntegrationTest,
       MultipleFillerDeletesValidateCoverageAndIntersection)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, multiDeleteInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 3;
  Network& network = *helper.getNetwork();
  Node* first = network.getNode(targetRow * kColCount + targetCol);
  Node* second = network.getNode(targetRow * kColCount + targetCol + 1);
  Node* outside = network.getNode(targetRow * kColCount + targetCol + 2);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(outside, nullptr);

  Node temporary;
  temporary.setId(first->getId());
  temporary.setDbInst(first->getDbInst());
  temporary.setMaster(network.getMaster(6));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{targetCol * kSiteWidth});
  temporary.setBottom(DbuY{targetRow * kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);

  CheckRequest request{&temporary,
                              GridX{targetCol},
                              GridY{targetRow},
                              PhysOrientationE::MX,
                              {deleteRecord(*first)}};
  CheckResult result = checker.checkDirect(request);
  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "target_overlaps_unchanged_instance"));

  request.overlayChanges = {deleteRecord(*first),
                            deleteRecord(*second),
                            deleteRecord(*outside)};
  result = checker.checkDirect(request);
  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "target_overlay_does_not_intersect"));

  // Keep full coverage so the duplicate is the only invalid input.
  request.overlayChanges = {deleteRecord(*first), deleteRecord(*second), deleteRecord(*first)};
  result = checker.checkDirect(request);
  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "duplicate_target_overlay"));
  const auto rejected = fillerRepair::FillerRepairEngine(checker).repair(request);
  EXPECT_FALSE(rejected.hasSolution);
  EXPECT_TRUE(rejected.changes.empty());
  checker.setFillerRepairEnabled(true);
  FillerChanges output;
  EXPECT_FALSE(checker.check(&temporary, request.x, request.y, request.orientation, output, request.overlayChanges));
  EXPECT_TRUE(output.empty());

  Node* standardCell
      = network.getNode(targetRow * kColCount + targetCol + 3);
  ASSERT_NE(standardCell, nullptr);
  ASSERT_FALSE(standardCell->isFiller());
  request.overlayChanges = {deleteRecord(*first), deleteRecord(*standardCell)};
  result = checker.checkDirect(request);
  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "target_overlaps_unchanged_instance"));
}

TEST_P(FillerRepairIntegrationTest,
       NonExactSingleFillerReturnsDeleteAndReleasedSiteAddition)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, nonExactInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 3;
  Network& network = *helper.getNetwork();
  fillerSetting fillerOptions(nullptr);
  fillerOptions.setPrefix("UNIT_PREFIX");
  network.setFillerSetting(&fillerOptions);
  Node* wideFiller = network.getNode(nodeId(targetRow, targetCol));
  ASSERT_NE(wideFiller, nullptr);
  ASSERT_TRUE(wideFiller->isFiller());
  ASSERT_EQ(wideFiller->getWidth().v, 2 * kSiteWidth);

  Node temporary;
  temporary.setId(wideFiller->getId());
  temporary.setDbInst(wideFiller->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{targetCol * kSiteWidth});
  temporary.setBottom(DbuY{targetRow * kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);
  std::vector<CellChangeRecord> overlay{deleteRecord(*wideFiller)};
  const CheckRequest request{&temporary,
                             GridX{targetCol},
                             GridY{targetRow},
                             PhysOrientationE::MX,
                             overlay};

  // With no implant rules the target-only snapshot is legal. Non-exact
  // geometry must still dispatch repair instead of returning early.
  EXPECT_TRUE(checker.checkDirect(request).isLegal);
  const MasterId originalMaster = wideFiller->getMaster()->getId();
  FillerChanges changes;
  ::testing::internal::CaptureStdout();
  const bool repaired = checker.check(&temporary,
                                      GridX{targetCol},
                                      GridY{targetRow},
                                      PhysOrientationE::MX,
                                      changes,
                                      overlay);
  const std::string repairLog = ::testing::internal::GetCapturedStdout();
  EXPECT_TRUE(repaired);

  ASSERT_EQ(changes.size(), 2U);
  ASSERT_EQ(countChanges(changes, OpType::Delete), 1u);
  ASSERT_EQ(countChanges(changes, OpType::Add), 1u);
  EXPECT_EQ(changes.front().cell_data_, overlay.front().cell_data_);
  const CellChangeRecord& addition = changes.back();
  EXPECT_EQ(addition.op_, OpType::Add);
  const std::string* name = std::get_if<std::string>(&addition.cell_data_);
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(*name, "UNIT_PREFIX_FILLER_REPAIR_1_4_W10_H1_0_C" + std::to_string(wideFiller->getId()) + "_F1");
  expectRepairLog(repairLog, {"REPAIR SUCCESS", "Caller Delete overlay #1", "DELETE (caller input)",
                              "Returned repair change #1", "ADD", *name, "new master id",
                              "new master name", "new site width", "new orientation"});
  EXPECT_EQ(addition.x_.getStorage(), 4 * kSiteWidth);
  EXPECT_EQ(addition.y_.getStorage(), targetRow * kRowHeight);
  EXPECT_TRUE(network.getMaster(
                  network.getMasterId(addition.new_lib_cell_))->isFiller());
  EXPECT_EQ(wideFiller->getMaster()->getId(), originalMaster);
}

TEST_P(FillerRepairIntegrationTest,
       NonExactMultipleFillersAddOnlyTheReleasedDifference)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, nonExactInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  constexpr RowId targetRow = 1;
  Network& network = *helper.getNetwork();
  Node* wideFiller = network.getNode(nodeId(targetRow, 3));
  Node* rightFiller = network.getNode(nodeId(targetRow, 5));
  ASSERT_NE(wideFiller, nullptr);
  ASSERT_NE(rightFiller, nullptr);
  ASSERT_TRUE(wideFiller->isFiller());
  ASSERT_TRUE(rightFiller->isFiller());

  Node temporary;
  temporary.setId(wideFiller->getId());
  temporary.setDbInst(wideFiller->getDbInst());
  temporary.setMaster(network.getMaster(7));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{4 * kSiteWidth});
  temporary.setBottom(DbuY{targetRow * kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);
  std::vector<CellChangeRecord> overlay{deleteRecord(*rightFiller),
                                        deleteRecord(*wideFiller)};
  FillerChanges changes;

  ASSERT_TRUE(checker.check(&temporary,
                            GridX{4},
                            GridY{targetRow},
                            PhysOrientationE::MX,
                            changes,
                            overlay));
  ASSERT_EQ(changes.size(), 3U);
  EXPECT_EQ(countChanges(changes, OpType::Delete), 2u);
  EXPECT_EQ(changes.back().op_, OpType::Add);
  EXPECT_EQ(changes.back().x_.getStorage(), 3 * kSiteWidth);
  EXPECT_EQ(changes.back().y_.getStorage(), targetRow * kRowHeight);
}

TEST(FillerRepairRetilingTest, BufferCrossingTwoFillersCoversBothGapsInEitherDeleteOrder)
{
  // 32 sites before: [      F16       ][      F16       ]
  // Offset 5 after:  [F4][F1][      BUF16      ][  F8  ][F3]
  constexpr int site = 114, left = 4, row = 2;
  auto data = input();
  data.rules.clear();
  data.colCount = 40;
  data.siteWidth = site;
  data.masters = {master(0, 0, false, site), master(1, 0, false, 16 * site),
                  master(2, 0, true, 16 * site), master(3, 0, true, 8 * site),
                  master(4, 0, true, 4 * site), master(5, 0, true, 3 * site),
                  master(6, 0, true, 2 * site), master(7, 0, true, site)};
  data.fillerSetting.fillerMasterIds = {2, 3, 4, 5, 6, 7};
  data.placedInsts.clear();
  for (int y = 0; y < data.rowCount; ++y) {
    for (int x = 0; x < data.colCount;) {
      const bool wide = y == row && (x == left || x == left + 16);
      data.placedInsts.push_back({y * data.colCount + x, wide ? 2 : 0, y, x,
                                  y % 2 ? PhysOrientationE::MX : PhysOrientationE::R0, wide});
      x += wide ? 16 : 1;
    }
  }
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, data, 100);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  fillerRepair::FillerRepairEngine engine(checker);
  Network& network = *helper.getNetwork();
  auto* first = network.getNode(row * data.colCount + left);
  auto* second = network.getNode(row * data.colCount + left + 16);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  Node buffer;
  buffer.setId(-1);
  buffer.setMaster(network.getMaster(1));
  buffer.setType(Node::CELL);
  buffer.setWidth(DbuX{16 * site});
  buffer.setHeight(DbuY{kRowHeight});
  buffer.setBottom(DbuY{row * kRowHeight});
  buffer.setOrient(PhysOrientationE::R0);
  for (int offset = 1; offset < 16; ++offset) {
    buffer.setLeft(DbuX{(left + offset) * site});
    for (bool reverse : {false, true}) {
      SCOPED_TRACE(::testing::Message() << "offset=" << offset << " reverse=" << reverse);
      CheckRequest request{&buffer, GridX{left + offset}, GridY{row}, buffer.getOrient(),
                           {deleteRecord(*first), deleteRecord(*second)}};
      if (reverse) {
        std::reverse(request.overlayChanges.begin(), request.overlayChanges.end());
      }
      const auto result = engine.repair(request);
      ASSERT_TRUE(result.hasSolution);
      EXPECT_EQ(countChanges(result.changes, OpType::Delete), 2u);
      std::array<int, 32> coverage{};
      for (const auto& change : result.changes) {
        if (change.op_ != OpType::Add) {
          continue;
        }
        ASSERT_EQ(change.y_.getStorage(), row * kRowHeight);
        ASSERT_EQ(change.x_.getStorage() % site, 0);
        const int start = change.x_.getStorage() / site - left;
        const int id = network.getMasterId(change.new_lib_cell_);
        ASSERT_GE(id, 2);
        const int width = data.masters.at(id).width / site;
        ASSERT_GE(start, 0);
        ASSERT_LE(start + width, 32);
        for (int x = start; x < start + width; ++x) {
          ++coverage[x];
        }
      }
      for (int x = 0; x < 32; ++x) {
        EXPECT_EQ(coverage[x], x < offset || x >= offset + 16 ? 1 : 0) << "site=" << x;
      }
    }
  }
}

TEST_P(FillerRepairIntegrationTest,
       NonExactUnfillableReleasedSiteReturnsNoSolution)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(
      helper, nonExactInput(utilization, false), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 3;
  Network& network = *helper.getNetwork();
  Node* wideFiller = network.getNode(nodeId(targetRow, targetCol));
  ASSERT_NE(wideFiller, nullptr);
  Node temporary;
  temporary.setId(wideFiller->getId());
  temporary.setDbInst(wideFiller->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{targetCol * kSiteWidth});
  temporary.setBottom(DbuY{targetRow * kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);
  std::vector<CellChangeRecord> overlay{deleteRecord(*wideFiller)};
  FillerChanges changes;

  EXPECT_FALSE(checker.check(&temporary,
                             GridX{targetCol},
                             GridY{targetRow},
                             PhysOrientationE::MX,
                             changes,
                             overlay));
  EXPECT_TRUE(changes.empty());
}

TEST_P(FillerRepairIntegrationTest, LargerDeletedAreaMustActuallyContainTarget)
{
  auto data = input(GetParam());
  data.rules.clear();
  data.masters.push_back(twoRowMaster(6, true, 2 * kSiteWidth));
  data.masters.push_back(master(7, 0, false, 3 * kSiteWidth));
  data.fillerSetting.fillerMasterIds.push_back(6);
  data.placedInsts.erase(
      std::remove_if(data.placedInsts.begin(),
                     data.placedInsts.end(),
                     [](const PlacedInst& placed) {
                       return (placed.rowId <= 1 && placed.colId >= 2
                               && placed.colId < 4)
                              || (placed.rowId == 0 && placed.colId >= 4
                                  && placed.colId < 6);
                     }),
      data.placedInsts.end());
  data.placedInsts.push_back(
      {nodeId(0, 2), 6, 0, 2, PhysOrientationE::R0, true});
  ImplantLayerCheckerHelper helper;
  helper.initialize(data);  // intentionally includes uncovered target sites
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  const Node* removed = helper.getNetwork()->getNode(nodeId(0, 2));
  ASSERT_NE(removed, nullptr);
  Node temporary;
  temporary.setId(removed->getId());
  temporary.setDbInst(removed->getDbInst());
  temporary.setMaster(helper.getNetwork()->getMaster(7));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{3 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  const CheckRequest request{&temporary,
                             GridX{3},
                             GridY{0},
                             PhysOrientationE::R0,
                             {deleteRecord(*removed)}};
  // Four deleted sites are more than three target sites, but do not contain
  // the target. Area/bounding-box comparisons must not accept this request.
  const auto direct = checker.checkDirect(request);
  EXPECT_FALSE(direct.isLegal);
  EXPECT_TRUE(hasDiagnostic(direct, "incomplete_target_overlay"));
  fillerRepair::FillerRepairEngine engine(checker);
  const auto result = engine.repair(request);
  EXPECT_FALSE(result.hasSolution);
  EXPECT_TRUE(result.changes.empty());
  EXPECT_EQ(removed->getMaster()->getId(), 6);
}

TEST_P(FillerRepairIntegrationTest,
       TwoRowTargetAcceptsMultipleFillerExactCover)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, twoRowMultiDeleteInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  fillerRepair::FillerRepairEngine engine(checker);
  ASSERT_TRUE(engine.isReady());

  Network& network = *helper.getNetwork();
  Node* first = network.getNode(10);
  Node* second = network.getNode(11);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  Node temporary;
  temporary.setId(first->getId());
  temporary.setDbInst(first->getDbInst());
  temporary.setMaster(network.getMaster(1));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{2 * kRowHeight});
  temporary.setLeft(DbuX{2 * kSiteWidth});
  temporary.setBottom(DbuY{0});
  temporary.setOrient(PhysOrientationE::R0);
  CheckRequest request{&temporary,
                              GridX{2},
                              GridY{0},
                              PhysOrientationE::R0,
                              {deleteRecord(*second), deleteRecord(*first)}};
  const MasterId firstMaster = first->getMaster()->getId();
  const MasterId secondMaster = second->getMaster()->getId();

  const fillerRepair::RepairOutcome outcome = engine.repair(request);

  EXPECT_TRUE(outcome.hasSolution);
  ASSERT_EQ(outcome.changes.size(), 2u);
  EXPECT_EQ(countChanges(outcome.changes, OpType::Delete), 2u);
  EXPECT_EQ(first->getMaster()->getId(), firstMaster);
  EXPECT_EQ(second->getMaster()->getId(), secondMaster);
}

TEST_P(FillerRepairIntegrationTest, MalformedOverlayRecordsFailClosed)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 4;
  Network& network = *helper.getNetwork();
  Node* replaced = network.getNode(targetRow * kColCount + targetCol);
  ASSERT_NE(replaced, nullptr);
  ASSERT_NE(replaced->getMaster(), nullptr);

  Node temporary;
  temporary.setId(replaced->getId());
  temporary.setDbInst(replaced->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(replaced->getWidth());
  temporary.setHeight(replaced->getHeight());
  temporary.setLeft(replaced->getLeft());
  temporary.setBottom(replaced->getBottom());
  temporary.setOrient(replaced->getOrient());
  CheckRequest request{&temporary,
                              GridX{targetCol},
                              GridY{targetRow},
                              replaced->getOrient(),
                              {deleteRecord(*replaced)}};

  request.overlayChanges.clear();
  CheckResult result = checker.checkDirect(request);
  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "invalid_target_overlay_count"));

  CellChangeRecord malformed = deleteRecord(*replaced);
  malformed.op_ = OpType::Replace;
  request.overlayChanges = {malformed};
  result = checker.checkDirect(request);
  EXPECT_TRUE(hasDiagnostic(result, "invalid_target_overlay"));

  malformed = deleteRecord(*replaced);
  malformed.cell_data_ = std::string("not-a-leaf-cell");
  request.overlayChanges = {malformed};
  result = checker.checkDirect(request);
  EXPECT_TRUE(hasDiagnostic(result, "invalid_target_overlay"));

  malformed = deleteRecord(*replaced);
  malformed.cell_data_ = LeafCellID(0, 99999);
  request.overlayChanges = {malformed};
  result = checker.checkDirect(request);
  EXPECT_TRUE(hasDiagnostic(result, "unknown_target_overlay"));

  malformed = deleteRecord(*replaced);
  malformed.orig_lib_cell_ = network.getMaster(1)->getDbMaster();
  request.overlayChanges = {malformed};
  result = checker.checkDirect(request);
  EXPECT_TRUE(hasDiagnostic(result, "target_original_master_mismatch"));

  request.cell = nullptr;
  request.overlayChanges = {deleteRecord(*replaced)};
  result = checker.checkDirect(request);
  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "removal_requires_filler_repair"));
  EXPECT_EQ(replaced->getMaster()->getId(), 2);
}

TEST_P(FillerRepairIntegrationTest,
       RemoveOnlySingleRowStandardCellReturnsAnUncommittedCompleteTiling)
{
  for (RowId row : {1, 2}) {
    SCOPED_TRACE(row);
    ImplantLayerCheckerHelper helper;
    initializeFixture(helper, removalInput(GetParam(), row, 2), GetParam());
    Grid& grid = *helper.getGrid();
    Network& network = *helper.getNetwork();
    ImplantLayerChecker checker(&grid, nullptr, &network);
    helper.initChecker(checker);
    const Node* old = network.getNode(nodeId(row, 4));
    ASSERT_NE(old, nullptr);
    ASSERT_FALSE(old->isFiller());
    const auto before = placementSnapshot(grid, network);
    const fillerRepair::FillerRepairEngine engine(checker);
    ASSERT_TRUE(engine.isReady());
    const CheckRequest request{nullptr, GridX{4}, GridY{row}, old->getOrient(),
                               {deleteRecord(*old)}};
    const auto outcome = engine.repair(request);
    ASSERT_TRUE(outcome.hasSolution);
    EXPECT_EQ(countChanges(outcome.changes, OpType::Add), 2u);
    expectRemovalTiling(outcome, request, *old, checker);
    EXPECT_EQ(placementSnapshot(grid, network), before);
    EXPECT_EQ(network.getNode(old->getDbInst()), old);
  }
}

TEST(FillerRepairConcurrencyTest, RepeatedRemovalProbesGiveEveryAddAUniqueSerial)
{
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, removalInput(kDefaultUtilization, 2, 2), kDefaultUtilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  const fillerRepair::FillerRepairEngine engine(checker);
  const Node* old = helper.getNetwork()->getNode(nodeId(2, 4));
  ASSERT_NE(old, nullptr);
  const CheckRequest request{nullptr, GridX{4}, GridY{2}, old->getOrient(), {deleteRecord(*old)}};

  // All workers repair the same two sites without committing any of the results.
  constexpr size_t kWorkers = 8;
  std::array<std::thread, kWorkers> workers;
  std::array<std::array<fillerRepair::RepairOutcome, 32>, kWorkers> results;
  for (size_t i = 0; i < workers.size(); ++i) {
    workers[i] = std::thread([&, i] {
      for (auto& result : results[i]) {
        result = engine.repair(request);
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  std::set<std::string> serials;
  for (const auto& batch : results) {
    for (const auto& result : batch) {
      ASSERT_TRUE(result.hasSolution);
      ASSERT_EQ(result.changes.size(), 2u);
      for (const auto& change : result.changes) {
        ASSERT_EQ(change.op_, OpType::Add);
        const auto& name = std::get<std::string>(change.cell_data_);
        const auto suffix = name.rfind("_F");
        ASSERT_NE(suffix, std::string::npos);
        ASSERT_LT(suffix + 2, name.size());
        EXPECT_EQ(name.find_first_not_of("0123456789", suffix + 2), std::string::npos);
        ASSERT_TRUE(serials.insert(name.substr(suffix + 2)).second) << name;
      }
    }
  }
}

TEST_P(FillerRepairIntegrationTest,
       RemoveOnlyTwoRowStandardCellUsesAlignedTwoRowFillersWithoutMutation)
{
  auto data = removalInput(GetParam(), 2, 2, 2);
  data.masters.push_back(twoRowMaster(7, true, kSiteWidth));
  data.fillerSetting.fillerMasterIds = {7};
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, data, GetParam());
  Grid& grid = *helper.getGrid();
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(&grid, nullptr, &network);
  helper.initChecker(checker);
  const Node* old = network.getNode(nodeId(2, 4));
  ASSERT_NE(old, nullptr);
  ASSERT_FALSE(old->isFiller());
  const auto before = placementSnapshot(grid, network);
  const fillerRepair::FillerRepairEngine engine(checker);
  ASSERT_TRUE(engine.isReady());
  const CheckRequest request{nullptr, GridX{4}, GridY{2}, old->getOrient(),
                             {deleteRecord(*old)}};
  const auto outcome = engine.repair(request);
  ASSERT_TRUE(outcome.hasSolution);
  EXPECT_EQ(countChanges(outcome.changes, OpType::Add), 2u);
  for (const auto& change : outcome.changes) {
    EXPECT_EQ(change.new_lib_cell_, network.getMaster(7)->getDbMaster());
    EXPECT_EQ(change.orientation_, PhysOrientationE::R0);
  }
  expectRemovalTiling(outcome, request, *old, checker);
  EXPECT_EQ(placementSnapshot(grid, network), before);
}

TEST_P(FillerRepairIntegrationTest,
       RemoveOnlyUnfillableStandardCellReturnsNoPartialChanges)
{
  auto data = removalInput(GetParam(), 1, 3);
  data.rules.clear();
  data.masters.push_back(master(7, 0, true, 2 * kSiteWidth));
  data.fillerSetting.fillerMasterIds = {7};
  for (MasterId id : {3, 4, 5}) {
    data.masters[static_cast<size_t>(id)].isFiller = false;
  }
  for (PlacedInst& placed : data.placedInsts) {
    if (placed.masterId >= 3 && placed.masterId <= 5) {
      placed.isFiller = false;
    }
  }
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, data, GetParam());
  Grid& grid = *helper.getGrid();
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(&grid, nullptr, &network);
  helper.initChecker(checker);
  const Node* old = network.getNode(nodeId(1, 4));
  ASSERT_NE(old, nullptr);
  const auto before = placementSnapshot(grid, network);
  const fillerRepair::FillerRepairEngine engine(checker);
  ASSERT_TRUE(engine.isReady());
  const CheckRequest request{nullptr, GridX{4}, GridY{1}, old->getOrient(),
                             {deleteRecord(*old)}};
  const auto outcome = engine.repair(request);
  EXPECT_FALSE(outcome.hasSolution);
  EXPECT_TRUE(outcome.changes.empty());
  EXPECT_EQ(placementSnapshot(grid, network), before);
  EXPECT_EQ(network.getNode(old->getDbInst()), old);
}

TEST_P(FillerRepairIntegrationTest,
       StandardCellReplacementSupportsMoveAndFootprintChange)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, nonExactInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 6;
  Network& network = *helper.getNetwork();
  Node* replaced = network.getNode(targetRow * kColCount + targetCol);
  ASSERT_NE(replaced, nullptr);
  ASSERT_FALSE(replaced->isFiller());
  const MasterId oldMaster = replaced->getMaster()->getId();
  Node* rightFiller = network.getNode(nodeId(targetRow, targetCol + 1));
  Node* wideFiller = network.getNode(nodeId(targetRow, 3));
  ASSERT_NE(rightFiller, nullptr);
  ASSERT_NE(wideFiller, nullptr);
  ASSERT_TRUE(rightFiller->isFiller());
  ASSERT_TRUE(wideFiller->isFiller());

  Node temporary;
  temporary.setId(replaced->getId());
  temporary.setDbInst(replaced->getDbInst());
  temporary.setType(Node::CELL);
  temporary.setLeft(replaced->getLeft());
  temporary.setBottom(replaced->getBottom());
  temporary.setOrient(replaced->getOrient());
  CheckRequest request{&temporary,
                              GridX{targetCol},
                              GridY{targetRow},
                              replaced->getOrient(),
                              {deleteRecord(*replaced)}};

  temporary.setMaster(network.getMaster(7));
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  // Size up keeps the old standard-cell identity and consumes its right filler.
  request.overlayChanges.push_back(deleteRecord(*rightFiller));
  EXPECT_TRUE(checker.checkDirect(request).isLegal);
  FillerChanges resized;
  ASSERT_TRUE(checker.check(&temporary, request.x, request.y,
                            request.orientation, resized,
                            request.overlayChanges));
  ASSERT_EQ(resized.size(), 1u);
  EXPECT_EQ(resized.front().op_, OpType::Delete);
  EXPECT_EQ(resized.front().cell_data_, CellData{rightFiller->getDbInst()});

  // Directly move the narrower target; refill both the old site and the destination gap.
  temporary.setMaster(network.getMaster(0));
  temporary.setWidth(DbuX{kSiteWidth});
  request.x = GridX{3};
  request.overlayChanges = {deleteRecord(*replaced), deleteRecord(*wideFiller)};
  FillerChanges moved;
  ASSERT_TRUE(checker.check(&temporary, request.x, request.y,
                            request.orientation, moved,
                            request.overlayChanges));
  EXPECT_EQ(countChanges(moved, OpType::Delete), 1u);
  EXPECT_EQ(countChanges(moved, OpType::Add), 2u);
  std::vector<int64_t> filledX;
  for (const auto& change : moved) {
    if (change.op_ == OpType::Add) {
      filledX.push_back(change.x_.getStorage());
    } else {
      EXPECT_EQ(change.cell_data_, CellData{wideFiller->getDbInst()});
    }
  }
  std::sort(filledX.begin(), filledX.end());
  EXPECT_EQ(filledX, (std::vector<int64_t>{4 * kSiteWidth,
                                          targetCol * kSiteWidth}));
  EXPECT_EQ(replaced->getMaster()->getId(), oldMaster);
  EXPECT_EQ(replaced->getLeft().v, targetCol * kSiteWidth);
  EXPECT_EQ(temporary.getDbInst(), replaced->getDbInst());
}

TEST_P(FillerRepairIntegrationTest,
       MultiFillerOverlayRejectsFillersUnrelatedToTarget)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, multiDeleteInput(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);

  constexpr RowId targetRow = 1;
  Network& network = *helper.getNetwork();
  Node* first = network.getNode(targetRow * kColCount + 3);
  Node* second = network.getNode(targetRow * kColCount + 4);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);

  Node temporary;
  temporary.setId(first->getId());
  temporary.setDbInst(first->getDbInst());
  temporary.setMaster(network.getMaster(6));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{5 * kSiteWidth});
  temporary.setBottom(DbuY{targetRow * kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);
  const CheckRequest request{&temporary,
                                    GridX{5},
                                    GridY{targetRow},
                                    PhysOrientationE::MX,
                                    {deleteRecord(*first),
                                     deleteRecord(*second)}};

  const CheckResult result = checker.checkDirect(request);

  EXPECT_FALSE(result.isLegal);
  EXPECT_TRUE(hasDiagnostic(result, "target_overlay_does_not_intersect"));
}

TEST_P(FillerRepairIntegrationTest, DisabledRepairDoesNotPublishChanges)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(utilization), utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  ASSERT_FALSE(checker.isFillerRepairEnabled());

  constexpr RowId targetRow = 1;
  constexpr ColId targetCol = 4;
  Network& network = *helper.getNetwork();
  Node* replaced = network.getNode(targetRow * kColCount + targetCol);
  ASSERT_NE(replaced, nullptr);
  Node temporary;
  temporary.setId(replaced->getId());
  temporary.setDbInst(replaced->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(replaced->getWidth());
  temporary.setHeight(replaced->getHeight());
  temporary.setLeft(replaced->getLeft());
  temporary.setBottom(replaced->getBottom());
  temporary.setOrient(PhysOrientationE::MX);
  std::vector<CellChangeRecord> overlays{deleteRecord(*replaced)};
  FillerChanges changes;

  EXPECT_FALSE(checker.check(&temporary,
                             GridX{targetCol},
                             GridY{targetRow},
                             PhysOrientationE::MX,
                             changes,
                             overlays));
  EXPECT_TRUE(changes.empty());
}

TEST_P(FillerRepairIntegrationTest, ReusedCheckerReadsCommittedSwaps)
{
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(GetParam()), GetParam());
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(helper.getGrid(), nullptr, &network);
  helper.initChecker(checker);
  checker.setFillerRepairEnabled(true);
  Node* target = network.getNode(nodeId(1, 4));
  Node* bridge = network.getNode(nodeId(1, 5));
  ASSERT_NE(target, nullptr);
  ASSERT_NE(bridge, nullptr);
  Node temporary;
  temporary.setId(target->getId());
  temporary.setDbInst(target->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(target->getWidth());
  temporary.setHeight(target->getHeight());
  temporary.setLeft(target->getLeft());
  temporary.setBottom(target->getBottom());
  temporary.setOrient(target->getOrient());
  FillerChanges first;
  std::vector<CellChangeRecord> overlays{deleteRecord(*target)};
  ASSERT_TRUE(checker.check(&temporary, GridX{4}, GridY{1},
                            temporary.getOrient(), first, overlays));
  ASSERT_EQ(first.size(), 1U);
  ASSERT_EQ(first.front().new_lib_cell_, network.getMaster(3)->getDbMaster());

  // Simulate the caller's commit barrier. Same-size swaps keep Grid occupancy.
  target->setMaster(temporary.getMaster());
  bridge->setMaster(network.getMaster(3));
  temporary.setMaster(network.getMaster(2));
  FillerChanges second;
  overlays = {deleteRecord(*target)};
  ASSERT_TRUE(checker.check(&temporary, GridX{4}, GridY{1},
                            temporary.getOrient(), second, overlays));
  ASSERT_EQ(second.size(), 1U);
  EXPECT_EQ(second.front().op_, OpType::Replace);
  EXPECT_EQ(std::get<LeafCellID>(second.front().cell_data_), bridge->getDbInst());
  EXPECT_EQ(second.front().orig_lib_cell_, network.getMaster(3)->getDbMaster());
  EXPECT_EQ(second.front().new_lib_cell_, network.getMaster(5)->getDbMaster());
  EXPECT_EQ(bridge->getMaster()->getId(), 3);  // Repair itself is still read-only.
}

TEST_P(FillerRepairIntegrationTest, ReusedEngineReadsMovedPlacement)
{
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(GetParam()), GetParam());
  Grid& grid = *helper.getGrid();
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(&grid, nullptr, &network);
  helper.initChecker(checker);
  fillerRepair::FillerRepairEngine engine(checker);
  Node* target = network.getNode(nodeId(1, 4));
  Node* bridge = network.getNode(nodeId(1, 5));
  ASSERT_NE(target, nullptr);
  ASSERT_NE(bridge, nullptr);
  Node temporary;
  temporary.setId(target->getId());
  temporary.setDbInst(target->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(target->getWidth());
  temporary.setHeight(target->getHeight());
  temporary.setLeft(target->getLeft());
  temporary.setBottom(target->getBottom());
  temporary.setOrient(target->getOrient());
  CheckRequest request{&temporary, GridX{4}, GridY{1}, temporary.getOrient(),
                       {deleteRecord(*target)}};
  const auto first = engine.repair(request);
  ASSERT_TRUE(first.hasSolution);
  ASSERT_EQ(first.changes.size(), 1U);

  // Move the placement between calls: translate X, exchange two rows, and
  // mirror X. Keep Grid occupancy and Network coordinates synchronized.
  for (RowId row = 0; row < kRowCount; ++row) {
    for (ColId col = 0; col < kColCount; ++col) {
      grid.gridPixel(GridX{col}, GridY{row})->cell = nullptr;
    }
  }
  for (auto& [id, node] : network.getNodes()) {
    (void) id;
    const RowId oldRow = grid.gridSnapDownY(node.get()).v;
    const RowId row = oldRow == 1 ? 2 : oldRow == 2 ? 1 : oldRow;
    node->setLeft(DbuX{node->getLeft().v + 2 * kSiteWidth});
    node->setBottom(DbuY{row * kRowHeight});
    node->setOrient(row % 2 == 0 ? PhysOrientationE::MY
                                : PhysOrientationE::R180);
    grid.gridPixel(grid.gridX(node.get()), GridY{row})->cell = node.get();
  }
  temporary.setLeft(target->getLeft());
  temporary.setBottom(target->getBottom());
  temporary.setOrient(target->getOrient());
  request = {&temporary, GridX{6}, GridY{2}, temporary.getOrient(),
             {deleteRecord(*target)}};
  const auto second = engine.repair(request);
  ASSERT_TRUE(second.hasSolution);
  ASSERT_EQ(second.changes.size(), 1U);
  EXPECT_EQ(std::get<LeafCellID>(second.changes.front().cell_data_),
            bridge->getDbInst());
  EXPECT_EQ(second.changes.front().x_.getStorage(), 7 * kSiteWidth);
  EXPECT_EQ(second.changes.front().y_.getStorage(), 2 * kRowHeight);
  EXPECT_EQ(second.changes.front().orientation_, PhysOrientationE::MY);
  const fillerRepair::FillerRepairEngine fresh(checker);
  EXPECT_TRUE(sameChanges(second.changes, fresh.repair(request).changes));
  std::array<fillerRepair::RepairOutcome, 4> parallel;
  std::array<std::thread, 4> workers;
  for (size_t i = 0; i < workers.size(); ++i) {
    workers[i] = std::thread([&engine, &request, &parallel, i] {
      parallel[i] = engine.repair(request);
    });
  }
  for (std::thread& worker : workers) {
    worker.join();
  }
  for (const auto& outcome : parallel) {
    EXPECT_TRUE(outcome.hasSolution);
    EXPECT_TRUE(sameChanges(outcome.changes, second.changes));
  }
}

TEST_P(FillerRepairIntegrationTest, ReusedEngineReadsCommittedAddAndDelete)
{
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, nonExactInput(GetParam()), GetParam());
  Grid& grid = *helper.getGrid();
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(&grid, nullptr, &network);
  helper.initChecker(checker);
  const fillerRepair::FillerRepairEngine engine(checker);
  Node* wide = network.getNode(nodeId(1, 3));
  ASSERT_NE(wide, nullptr);
  const CellChangeRecord removed = deleteRecord(*wide);
  Node temporary;
  temporary.setId(wide->getId());
  temporary.setDbInst(wide->getDbInst());
  temporary.setMaster(network.getMaster(0));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(wide->getLeft());
  temporary.setBottom(wide->getBottom());
  temporary.setOrient(wide->getOrient());
  CheckRequest request{&temporary, GridX{3}, GridY{1}, temporary.getOrient(),
                       {removed}};
  const auto first = engine.repair(request);
  ASSERT_TRUE(first.hasSolution);
  ASSERT_EQ(first.changes.size(), 2U);
  ASSERT_EQ(first.changes.front().op_, OpType::Delete);
  ASSERT_EQ(first.changes.back().op_, OpType::Add);

  // Commit the target and generated filler with fresh sparse Network ids and
  // distinct DB ids; synthetic overlay ids must not survive into the next call.
  grid.gridPixel(GridX{3}, GridY{1})->cell = nullptr;
  grid.gridPixel(GridX{4}, GridY{1})->cell = nullptr;
  network.deleteNode(wide);
  for (int offset = 0; offset < 2; ++offset) {
    auto node = std::make_unique<Node>();
    node->setId(1000 + offset);
    node->setDbInst(LeafCellID(0, 2000 + offset));
    node->setMaster(network.getMaster(
        offset == 0 ? 0
                    : network.getMasterId(first.changes.back().new_lib_cell_)));
    node->setType(offset == 0 ? Node::CELL : Node::FILLER);
    node->setWidth(DbuX{kSiteWidth});
    node->setHeight(DbuY{kRowHeight});
    node->setLeft(DbuX{(3 + offset) * kSiteWidth});
    node->setBottom(DbuY{kRowHeight});
    node->setOrient(temporary.getOrient());
    node->setPlaced(true);
    grid.gridPixel(GridX{3 + offset}, GridY{1})->cell = node.get();
    network.addNode(std::move(node));
  }
  EXPECT_FALSE(engine.repair(request).hasSolution);  // Old Delete is stale.
  Node* added = network.getNode(1001);
  ASSERT_NE(added, nullptr);
  temporary.setId(added->getId());
  temporary.setDbInst(added->getDbInst());
  temporary.setLeft(added->getLeft());
  request = {&temporary, GridX{4}, GridY{1}, temporary.getOrient(),
             {deleteRecord(*added)}};
  ASSERT_TRUE(checker.checkDirect(request).isLegal);
  const auto second = engine.repair(request);
  EXPECT_TRUE(second.hasSolution);
  ASSERT_EQ(second.changes.size(), 1u);
  EXPECT_EQ(second.changes.front().op_, OpType::Delete);
  EXPECT_EQ(second.changes.front().cell_data_, CellData{added->getDbInst()});
  EXPECT_EQ(network.getNodeId(added->getDbInst()), 1001);
}

TEST_P(FillerRepairIntegrationTest, EngineDoesNotCacheAbsenceOfPlacedFillers)
{
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(GetParam()), GetParam());
  Network& network = *helper.getNetwork();
  std::vector<Node*> fillers;
  for (auto& [id, node] : network.getNodes()) {
    (void) id;
    if (node->isFiller()) {
      fillers.push_back(node.get());
      node->setMaster(network.getMaster(node->getMaster()->getId() - 3));
      node->setType(Node::CELL);
    }
  }
  ImplantLayerChecker checker(helper.getGrid(), nullptr, &network);
  helper.initChecker(checker);
  const fillerRepair::FillerRepairEngine engine(checker);
  Node* target = network.getNode(nodeId(1, 4));
  ASSERT_NE(target, nullptr);
  Node temporary;
  temporary.setId(target->getId());
  temporary.setDbInst(target->getDbInst());
  temporary.setMaster(target->getMaster());
  temporary.setType(Node::CELL);
  temporary.setWidth(target->getWidth());
  temporary.setHeight(target->getHeight());
  temporary.setLeft(target->getLeft());
  temporary.setBottom(target->getBottom());
  temporary.setOrient(target->getOrient());
  CheckRequest request{&temporary, GridX{4}, GridY{1}, temporary.getOrient(),
                       {deleteRecord(*target)}};
  ASSERT_TRUE(engine.repair(request).hasSolution);
  for (Node* filler : fillers) {
    filler->setMaster(network.getMaster(filler->getMaster()->getId() + 3));
    filler->setType(Node::FILLER);
  }
  temporary.setMaster(network.getMaster(0));
  const auto result = engine.repair(request);
  EXPECT_TRUE(result.hasSolution);
  ASSERT_EQ(result.changes.size(), 1U);
  EXPECT_EQ(result.changes.front().new_lib_cell_,
            network.getMaster(3)->getDbMaster());
}

TEST_P(FillerRepairIntegrationTest, NonExactRepairReturnsVerifiedAddAndSwap)
{
  for (bool removeStd : {false, true}) {
    SCOPED_TRACE(removeStd);
    const int utilization = GetParam();
    auto data = nonExactInput(utilization);
    int ruleId = 0;
    for (int layer = 0; layer < 6; ++layer) {
      // The new F2 target plus its added neighbor cover only two sites. The
      // three-site rule forces a swap of the surviving filler on its right.
      data.rules.emplace_back(ruleId++,
                              RuleSource::Width,
                              layer,
                              (layer == 1 || layer == 4 ? 3 : 2) * kSiteWidth);
      data.rules.emplace_back(
          ruleId++, RuleSource::Spacing, layer, 2 * kSiteWidth);
    }
    data.masters[6] = master(6, 2, !removeStd, 2 * kSiteWidth);
    for (auto& placed : data.placedInsts) {
      if (placed.masterId == 6) {
        placed.isFiller = !removeStd;
      } else {
        placed.masterId = placed.isFiller ? 3 : 0;
        if (placed.rowId == 1 && placed.colId == 5) {
          placed.masterId = 5;
        }
      }
    }
    ImplantLayerCheckerHelper helper;
    initializeFixture(helper, data, utilization);
    ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
    helper.initChecker(checker);
    Network& network = *helper.getNetwork();
    const Node* removed = network.getNode(nodeId(1, 3));
    ASSERT_NE(removed, nullptr);
    Node temporary;
    temporary.setId(removed->getId());
    temporary.setDbInst(removed->getDbInst());
    temporary.setMaster(network.getMaster(1));
    temporary.setType(Node::CELL);
    temporary.setWidth(DbuX{kSiteWidth});
    temporary.setHeight(DbuY{kRowHeight});
    temporary.setLeft(DbuX{4 * kSiteWidth});
    temporary.setBottom(DbuY{kRowHeight});
    temporary.setOrient(PhysOrientationE::MX);
    const CheckRequest request{&temporary,
                               GridX{4},
                               GridY{1},
                               PhysOrientationE::MX,
                               {deleteRecord(*removed)}};
    const auto fullGuard
        = rect(0, 0, kColCount * kSiteWidth, kRowCount * kRowHeight - 1);
    const CellChangeRecord seed{OpType::Add,
                                std::string("SEED_FILLER"),
                                UvDist(3 * kSiteWidth),
                                UvDist(kRowHeight),
                                eLIB::LibCellID(0, 0),
                                network.getMaster(4)->getDbMaster(),
                                PhysOrientationE::MX};
    const auto seedCheck
        = checker.checkPlaceWithOverlays(request, fullGuard, {{seed}});
    ASSERT_EQ(seedCheck.size(), 1u);
    ASSERT_FALSE(seedCheck.front().isLegal);
    ASSERT_FALSE(seedCheck.front().violations.empty());
    fillerRepair::FillerRepairEngine engine(checker);
    const auto result = engine.repair(request);
    ASSERT_TRUE(result.hasSolution);
    EXPECT_EQ(std::count_if(result.changes.begin(),
                            result.changes.end(),
                            [](const auto& c) { return c.op_ == OpType::Add; }),
              1);
    EXPECT_GT(
        std::count_if(result.changes.begin(),
                      result.changes.end(),
                      [](const auto& c) { return c.op_ == OpType::Replace; }),
        0);
    EXPECT_EQ(countChanges(result.changes, OpType::Delete), removeStd ? 0u : 1u);
    const auto checked
        = checker.checkPlaceWithOverlays(
            request, fullGuard, {candidateChanges(result.changes)});
    ASSERT_EQ(checked.size(), 1u);
    EXPECT_TRUE(checked.front().isLegal);
    EXPECT_EQ(removed->getMaster()->getId(), 6);
    EXPECT_EQ(network.getNode(nodeId(1, 5))->getMaster()->getId(), 5);
  }
}

TEST_P(FillerRepairIntegrationTest, RetilingCanChangeTheSeedAddMasterInPlace)
{
  const int utilization = GetParam();
  auto data = nonExactInput(utilization);
  data.rules = input(utilization).rules;
  data.masters[6] = master(6, 2, true, 3 * kSiteWidth);
  data.masters[7] = master(7, 1, false, 2 * kSiteWidth);
  data.placedInsts.erase(std::remove_if(data.placedInsts.begin(),
                                        data.placedInsts.end(),
                                        [](const auto& p) {
                                          return p.rowId == 1 && p.colId == 5;
                                        }),
                         data.placedInsts.end());
  for (auto& placed : data.placedInsts) {
    if (placed.masterId != 6) {
      placed.masterId = placed.isFiller ? 3 : 0;
      if (placed.rowId == 1 && placed.colId < 2) {
        placed.masterId = placed.isFiller ? 4 : 1;
      } else if (placed.rowId == 1 && placed.colId == 2) {
        placed.masterId = 2;
      }
    }
  }
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, data, utilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  Network& network = *helper.getNetwork();
  const Node* removed = network.getNode(nodeId(1, 3));
  ASSERT_NE(removed, nullptr);
  Node temporary;
  temporary.setId(removed->getId());
  temporary.setDbInst(removed->getDbInst());
  temporary.setMaster(network.getMaster(7));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{2 * kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{4 * kSiteWidth});
  temporary.setBottom(DbuY{kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);
  const CheckRequest request{&temporary,
                             GridX{4},
                             GridY{1},
                             PhysOrientationE::MX,
                             {deleteRecord(*removed)}};
  const auto fullGuard
      = rect(0, 0, kColCount * kSiteWidth, kRowCount * kRowHeight - 1);
  const CellChangeRecord seed{OpType::Add,
                              std::string("SEED_FILLER"),
                              UvDist(3 * kSiteWidth),
                              UvDist(kRowHeight),
                              eLIB::LibCellID(0, 0),
                              network.getMaster(4)->getDbMaster(),
                              PhysOrientationE::MX};
  const auto seedCheck
      = checker.checkPlaceWithOverlays(request, fullGuard, {{seed}});
  ASSERT_EQ(seedCheck.size(), 1u);
  ASSERT_FALSE(seedCheck.front().isLegal);
  ASSERT_FALSE(seedCheck.front().violations.empty());
  fillerRepair::FillerRepairEngine engine(checker);
  const auto result = engine.repair(request);
  ASSERT_TRUE(result.hasSolution);
  ASSERT_EQ(result.changes.size(), 2u);
  EXPECT_EQ(result.changes.front().op_, OpType::Delete);
  const auto& addition = result.changes.back();
  EXPECT_EQ(addition.op_, OpType::Add);
  EXPECT_EQ(addition.new_lib_cell_, network.getMaster(5)->getDbMaster());
  EXPECT_EQ(addition.x_.getStorage(), 3 * kSiteWidth);
  EXPECT_EQ(addition.orientation_, PhysOrientationE::MX);
  const auto* name = std::get_if<std::string>(&addition.cell_data_);
  ASSERT_NE(name, nullptr);
  EXPECT_EQ(*name, "FILLER_REPAIR_1_3_W10_H1_0_C" + std::to_string(removed->getId()) + "_F1");
  const auto checked
      = checker.checkPlaceWithOverlays(
          request, fullGuard, {candidateChanges(result.changes)});
  ASSERT_EQ(checked.size(), 1u);
  EXPECT_TRUE(checked.front().isLegal);
  EXPECT_EQ(removed->getMaster()->getId(), 6);
}

TEST_P(FillerRepairIntegrationTest, CoherentVtSeedPreventsWideRemovalBudgetStarvation)
{
  constexpr int columns = 60;
  constexpr int oldWidth = 12;
  constexpr int oldColumn = 4;
  constexpr int destination = 15;
  constexpr int oldId = 2004;
  auto data = input(GetParam());
  data.colCount = columns;
  data.masters.push_back(master(6, 0, false, oldWidth * kSiteWidth));
  data.rules.clear();
  for (LayerId layer = 0; layer < 6; ++layer) {
    data.rules.emplace_back(layer, RuleSource::Width, layer, 13 * kSiteWidth);
  }
  data.placedInsts.clear();
  for (int row = 0; row < kRowCount; ++row) {
    for (int col = 0; col < columns * GetParam() / 100; ++col) {
      if (row == 2 && col > oldColumn && col < oldColumn + oldWidth) {
        continue;
      }
      const bool oldCell = row == 2 && col == oldColumn;
      const bool removedFiller = row == 0 && col == destination;
      data.placedInsts.push_back(
          {1000 * row + col,
           oldCell ? 6 : removedFiller ? 4 : row == 0 ? 1 : 0,
           row, col,
           row % 2 == 0 ? PhysOrientationE::R0 : PhysOrientationE::MX,
           removedFiller});
    }
  }
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, data, GetParam());
  Network& network = *helper.getNetwork();
  ImplantLayerChecker checker(helper.getGrid(), nullptr, &network);
  helper.initChecker(checker);
  const Node* oldCell = network.getNode(oldId);
  const Node* removedFiller = network.getNode(destination);
  ASSERT_NE(oldCell, nullptr);
  ASSERT_NE(removedFiller, nullptr);
  Node temporary;
  temporary.setId(oldCell->getId());
  temporary.setDbInst(oldCell->getDbInst());
  temporary.setMaster(network.getMaster(1));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  const CheckRequest request{&temporary, GridX{destination}, GridY{0},
                             PhysOrientationE::R0,
                             {deleteRecord(*oldCell), deleteRecord(*removedFiller)}};
  const auto fullGuard = rect(0, 0, columns * kSiteWidth,
                              kRowCount * kRowHeight - 1);

  // An all-HVT old-area seed has width 12 under WIDTH=13. Turning all twelve
  // unit fillers back to LVT exceeds the planner's subset cap. The coherent
  // LVT seed is already legal, so test it before spending the repair budget.
  FillerChanges knownSolution;
  for (int col = oldColumn; col < oldColumn + oldWidth; ++col) {
    knownSolution.push_back(
        {OpType::Add, std::string("KNOWN_") + std::to_string(col),
         UvDist(col * kSiteWidth), UvDist(2 * kRowHeight), LibCellID(),
         network.getMaster(3)->getDbMaster(), PhysOrientationE::R0});
  }
  const auto verified = checker.checkPlaceWithOverlays(request, fullGuard, {knownSolution});
  ASSERT_EQ(verified.size(), 1u);
  ASSERT_TRUE(verified.front().isLegal);
  fillerRepair::FillerRepairEngine engine(checker);
  const auto repaired = engine.repair(request);
  ASSERT_TRUE(repaired.hasSolution);
  EXPECT_EQ(countChanges(repaired.changes, OpType::Delete), 1u);
  EXPECT_EQ(countChanges(repaired.changes, OpType::Add), oldWidth);
  EXPECT_EQ(countChanges(repaired.changes, OpType::Replace), 0u);
  const auto checked = checker.checkPlaceWithOverlays(
      request, fullGuard, {candidateChanges(repaired.changes)});
  ASSERT_EQ(checked.size(), 1u);
  EXPECT_TRUE(checked.front().isLegal);
  EXPECT_EQ(oldCell->getMaster()->getId(), 6);
  EXPECT_EQ(helper.getGrid()->gridPixel(GridX{destination}, GridY{0})->cell,
            removedFiller);
}

TEST(FillerRepairBudgetTest, NonExactRepairSharesOneCheckerBudget)
{
  auto data = nonExactInput(kDefaultUtilization);
  data.masters[6] = master(6, 0, true, 4 * kSiteWidth);
  for (int vt = 0; vt < 3; ++vt) {
    data.masters.push_back(master(8 + vt, vt, true, 2 * kSiteWidth));
    data.fillerSetting.fillerMasterIds.push_back(8 + vt);
  }
  data.placedInsts.erase(
      std::remove_if(data.placedInsts.begin(),
                     data.placedInsts.end(),
                     [](const auto& p) {
                       return p.rowId == 1 && (p.colId == 5 || p.colId == 6);
                     }),
      data.placedInsts.end());
  for (auto& placed : data.placedInsts) {
    if (placed.masterId != 6) {
      placed.masterId = placed.isFiller ? 3 : 0;
    }
  }
  int ruleId = 0;
  for (int layer = 0; layer < 6; ++layer) {
    data.rules.emplace_back(ruleId++, RuleSource::Width, layer, 6 * kSiteWidth);
    data.rules.emplace_back(
        ruleId++, RuleSource::Spacing, layer, 2 * kSiteWidth);
  }
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, data, kDefaultUtilization);
  ImplantLayerChecker checker(helper.getGrid(), nullptr, helper.getNetwork());
  helper.initChecker(checker);
  Network& network = *helper.getNetwork();
  const Node* removed = network.getNode(nodeId(1, 3));
  ASSERT_NE(removed, nullptr);
  Node temporary;
  temporary.setId(removed->getId());
  temporary.setDbInst(removed->getDbInst());
  temporary.setMaster(network.getMaster(1));
  temporary.setType(Node::CELL);
  temporary.setWidth(DbuX{kSiteWidth});
  temporary.setHeight(DbuY{kRowHeight});
  temporary.setLeft(DbuX{4 * kSiteWidth});
  temporary.setBottom(DbuY{kRowHeight});
  temporary.setOrient(PhysOrientationE::MX);
  const CheckRequest request{&temporary,
                             GridX{4},
                             GridY{1},
                             PhysOrientationE::MX,
                             {deleteRecord(*removed)}};
  fillerRepair::FillerRepairEngine engine(checker);
  ::testing::internal::CaptureStdout();
  const auto result = engine.repair(request);
  const auto log = ::testing::internal::GetCapturedStdout();
  EXPECT_FALSE(result.hasSolution);
  EXPECT_TRUE(result.changes.empty());
  expectRepairLog(log, {"RepairBudgetExhausted"});
  std::istringstream lines(log);
  std::string line;
  int previous = 0;
  while (std::getline(lines, line)) {
    if (line.find("repair checker requests") != std::string::npos) {
      const int count = std::stoi(line.substr(line.find(':') + 1));
      EXPECT_GT(count, previous);
      EXPECT_LE(count, 2048);
      previous = count;
    }
  }
  EXPECT_EQ(previous, fillerRepair::debugLoggingDefault() ? 2048 : 0);
  for (const auto& placed : data.placedInsts) {
    ASSERT_NE(network.getNode(placed.instanceId), nullptr);
    EXPECT_EQ(network.getNode(placed.instanceId)->getMaster()->getId(),
              placed.masterId);
  }
}

TEST_P(FillerRepairIntegrationTest, EngineWithoutGridIsUnavailable)
{
  const int utilization = GetParam();
  ImplantLayerCheckerHelper helper;
  initializeFixture(helper, input(utilization), utilization);
  ImplantLayerChecker checker(nullptr, nullptr, helper.getNetwork());
  helper.initChecker(checker);

  const fillerRepair::FillerRepairEngine engine(checker);

  EXPECT_FALSE(engine.isReady());
}

INSTANTIATE_TEST_SUITE_P(
    PlacementUtilizations,
    FillerRepairIntegrationTest,
    ::testing::Values(50, 75, kDefaultUtilization),
    [](const ::testing::TestParamInfo<int>& info) {
      return "Utilization" + std::to_string(info.param);
    });

}  // namespace
}  // namespace dpl2::ipl
