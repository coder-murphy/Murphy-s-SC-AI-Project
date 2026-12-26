#include "Executor.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <vector>

#include "PlacementUtil.h"
#include "ProtossDefense.h"
#include "ProtossGround.h"

namespace scai
{
using namespace placement;

// Demand handlers are free functions (see note in Executor.h).
bool tryExecute(Runtime& rt, const Demand& d, int reserveM, int reserveG);
bool tryBuildStructure(Runtime& rt, const Demand& d);
bool tryTrain(Runtime& rt, const Demand& d, int reserveM, int reserveG);
bool tryAssignGas(Runtime& rt, const Demand& d);
bool tryResearch(Runtime& rt, const Demand& d);
void issueBatchedCombatMove(Runtime& rt, const std::vector<BWAPI::Unit>& units, const BWAPI::Position& target, bool forceMove);
void issueArmyOrder(Runtime& rt, const Order& o);
void manageOpeningScouts(Runtime& rt);
void manageEmergencyWorkerDefense(Runtime& rt);
void manageWorkers(Runtime& rt);

namespace
{
const int kActionGap = 2;   // frames between two execution attempts of the same demand
const int kFailGap = 24;    // frames before retrying a demand whose execution failed (1 second)
const int kOrderGap = 12;   // frames between two army order re-issues

bool canAfford(BWAPI::Player self, BWAPI::UnitType t)
{
  return self->minerals() >= t.mineralPrice() && self->gas() >= t.gasPrice();
}

// Nearest free geyser near any completed resource depot (main base preferred).
BWAPI::TilePosition findGeyserTileForBuild(const Runtime& rt, const BWAPI::TilePosition& base, const BWAPI::UnitType& refType)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return BWAPI::TilePositions::None;
  std::vector<BWAPI::TilePosition> depots;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->getType().isResourceDepot() && u->isCompleted())
      depots.push_back(u->getTilePosition());
  }
  if (depots.empty() && base.isValid()) depots.push_back(base);
  if (depots.empty()) return BWAPI::TilePositions::None;

  // Count existing and pending refineries per depot so each expansion gets gas
  // before stacking extra geysers at a rich main base.
  std::vector<int> depotRefCount(depots.size(), 0);
  auto assignDepot = [&](const BWAPI::TilePosition& tp) -> int
  {
    if (!tp.isValid()) return -1;
    const int gl = BWAPI::Broodwar->getGroundHeight(tp.x, tp.y) / 2;
    int bestIdx = -1;
    double bestDist = 14.01;
    for (size_t i = 0; i < depots.size(); ++i)
    {
      const int dl = BWAPI::Broodwar->getGroundHeight(depots[i].x + 1, depots[i].y + 1) / 2;
      if (gl != dl) continue;
      const double dd = tileDist(tp, depots[i]);
      if (dd < bestDist)
      {
        bestDist = dd;
        bestIdx = static_cast<int>(i);
      }
    }
    return bestIdx;
  };
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isRefinery()) continue;
    const int idx = assignDepot(u->getTilePosition());
    if (idx >= 0) ++depotRefCount[static_cast<size_t>(idx)];
  }
  for (const auto& pb : rt.pendingBuilds_)
  {
    if (!pb.type.isRefinery()) continue;
    const int idx = assignDepot(pb.tile);
    if (idx >= 0) ++depotRefCount[static_cast<size_t>(idx)];
  }

  struct Cand { BWAPI::TilePosition tp; int ownerRefs; double nearDepot; double dMain; };
  std::vector<Cand> cands;
  const BWAPI::Unitset& geysers = BWAPI::Broodwar->getStaticGeysers();
  for (auto& g : geysers)
  {
    if (!g) continue;
    const BWAPI::TilePosition gt = (g->exists() && g->getTilePosition().isValid())
      ? g->getTilePosition() : g->getInitialTilePosition();
    if (!gt.isValid()) continue;
    const int ownerIdx = assignDepot(gt);
    if (ownerIdx < 0) continue;
    const BWAPI::TilePosition& ownerDepot = depots[static_cast<size_t>(ownerIdx)];
    if (!BWAPI::Broodwar->hasPath(baseCenter(ownerDepot),
          tileToCenter(gt, refType.tileWidth(), refType.tileHeight())))
      continue;
    const double nearDepot = tileDist(gt, ownerDepot);
    const double dMain = base.isValid() ? tileDist(gt, base) : nearDepot;
    cands.push_back(Cand{ gt, depotRefCount[static_cast<size_t>(ownerIdx)], nearDepot, dMain });
  }
  std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b)
  {
    if (a.ownerRefs != b.ownerRefs) return a.ownerRefs < b.ownerRefs;
    if (a.nearDepot != b.nearDepot) return a.nearDepot < b.nearDepot;
    return a.dMain < b.dMain;
  });
  for (size_t i = 0; i < cands.size(); ++i)
    if (placementReady(rt, cands[i].tp, refType, true)) return cands[i].tp;
  return BWAPI::TilePositions::None;
}

bool isVisitedPos(const Runtime& rt, const BWAPI::Position& p)
{
  for (size_t i = 0; i < rt.attackVisited_.size(); ++i)
  {
    if (p.getDistance(rt.attackVisited_[i]) <= 5.0 * 32.0) return true;
  }
  return false;
}

}  // namespace

Executor::Executor()
  : nextOrderFrame_(0), lastOrderKey_("")
{
  for (int i = 0; i < ChCount; ++i)
  {
    hasDemand_[i] = false;
    nextActionFrame_[i] = 0;
  }
}

void Executor::reset()
{
  for (int i = 0; i < ChCount; ++i)
  {
    hasDemand_[i] = false;
    demand_[i] = Demand();
    nextActionFrame_[i] = 0;
  }
  nextOrderFrame_ = 0;
  lastOrderKey_.clear();
}

void Executor::setDemands(const DemandSet& ds)
{
  for (int i = 0; i < ChCount; ++i)
  {
    if (!ds.filled[i])
    {
      hasDemand_[i] = false;
      demand_[i] = Demand();
      continue;
    }
    const Demand& d = ds.slots[i];
    // A different demand may be attempted immediately; the same demand keeps its backoff timer.
    if (!hasDemand_[i] || d.kind != demand_[i].kind || d.label != demand_[i].label)
      nextActionFrame_[i] = 0;
    demand_[i] = d;
    hasDemand_[i] = true;
  }
}

void Executor::tick(Runtime& rt)
{
  if (!BWAPI::Broodwar->self()) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  PlayerState& b = rt.bb();

  // When supply headroom drops to <= 2 (real 1x supply) and no supply provider is currently
  // being built/trained, pause all other mineral-spending channels so supply is replenished first.
  BWAPI::Player self = BWAPI::Broodwar->self();
  const BWAPI::UnitType supplyProvider = self->getRace().getSupplyProvider();
  const bool needUrgentSupply = (b.supplyTotal < 200.0 && b.supplyLeft <= 2.0 &&
                                 supplyProvider.isValid() &&
                                 rt.countOwn(supplyProvider, true) <= rt.countOwn(supplyProvider, false));
  const bool defending = (b.mode == "defend");

  // Compute targeted mineral/gas reservations:
  //   - In defend mode: fund troops first, then protect supply and the natural's defenses.
  //   - Outside defend mode: reserve for ensureSupply, ready-to-start research, and (once
  //     economy reaches 10+ workers) the active ChBuild structure when its gas requirement is
  //     within 30 of ready so Marines/Medics/Research do not starve tech buildings.
  int trainReserveM = 0;
  int trainReserveG = 0;
  int buildReserveM = 0;
  int buildReserveG = 0;
  int expandReserveM = 0;
  int pendM = 0;
  int pendG = 0;
  rt.pendingBuildCost(pendM, pendG);

  const bool hasBasicCombatProd =
      (b.countDone(BWAPI::UnitTypes::Terran_Barracks) > 0 ||
       b.countDone(BWAPI::UnitTypes::Protoss_Gateway) > 0 ||
       b.countDone(BWAPI::UnitTypes::Zerg_Spawning_Pool) > 0);
  const int ownCombatProd =
      b.countDone(BWAPI::UnitTypes::Terran_Barracks) +
      b.countDone(BWAPI::UnitTypes::Terran_Factory) +
      b.countDone(BWAPI::UnitTypes::Terran_Starport) +
      b.countDone(BWAPI::UnitTypes::Protoss_Gateway) +
      b.countDone(BWAPI::UnitTypes::Protoss_Robotics_Facility) +
      b.countDone(BWAPI::UnitTypes::Protoss_Stargate);
  const int ownDepots = rt.countOwn(self->getRace().getResourceDepot(), true);
  const bool trainIsCombat = hasDemand_[ChTrain] && demand_[ChTrain].kind == DemandKind::TrainUnit &&
                             demand_[ChTrain].unit.isValid() && !demand_[ChTrain].unit.isWorker();
  const bool protectFirstTroops = hasBasicCombatProd && trainIsCombat && (b.armySupply < 4.0);
  const bool needSupplyBuild = hasDemand_[ChBuild] && demand_[ChBuild].label == "ensureSupply";
  const bool naturalDefense = hasDemand_[ChBuild] && protossDefense::isDefense(demand_[ChBuild]);
  const int essentialTurretsPerBase = (b.enemyAirSupplyPeak >= 2.0) ? 5 : 4;
  const bool turretNeedForBases =
      hasDemand_[ChBuild] &&
      demand_[ChBuild].unit == BWAPI::UnitTypes::Terran_Missile_Turret &&
      (b.enemyAirSupplyPeak >= 2.0 ||
       b.countAll(BWAPI::UnitTypes::Terran_Missile_Turret) < ownDepots * essentialTurretsPerBase);
  // Once three producers are online, continuous training can otherwise spend the
  // next building's minerals every cycle. Protect the opening production targets.
  const auto buildType = demand_[ChBuild].unit;
  const bool firstTechBuilding = hasDemand_[ChBuild] && b.countAll(buildType) == 0 &&
      (buildType == BWAPI::UnitTypes::Protoss_Robotics_Facility ||
       buildType == BWAPI::UnitTypes::Protoss_Stargate ||
       buildType == BWAPI::UnitTypes::Protoss_Observatory ||
       buildType == BWAPI::UnitTypes::Protoss_Citadel_of_Adun ||
       buildType == BWAPI::UnitTypes::Protoss_Robotics_Support_Bay ||
       buildType == BWAPI::UnitTypes::Protoss_Arbiter_Tribunal);
  const bool firstForge = buildType == BWAPI::UnitTypes::Protoss_Forge && b.countAll(buildType) == 0;
  const bool protossOpening = hasDemand_[ChBuild] && b.armySupply >= 8.0 &&
      (firstTechBuilding ||
       (buildType == BWAPI::UnitTypes::Protoss_Gateway && b.countAll(buildType) < 5) ||
       (buildType == BWAPI::UnitTypes::Protoss_Forge && b.countAll(buildType) < 2) ||
       (buildType == BWAPI::UnitTypes::Protoss_Cybernetics_Core && b.countAll(buildType) < 2) ||
       (b.armySupply >= 14.0 && ownDepots >= 2 && b.countAll(buildType) == 0 &&
        buildType == BWAPI::UnitTypes::Protoss_Templar_Archives) ||
       (buildType == BWAPI::UnitTypes::Protoss_Stargate && b.countAll(buildType) < 2));
  const bool buildIsEssential =
      !hasDemand_[ChBuild] ||
      needSupplyBuild ||
      demand_[ChBuild].label == "ensureGas" ||
      ownCombatProd < 3 ||
      firstForge || protossOpening || naturalDefense ||
      demand_[ChBuild].unit == BWAPI::UnitTypes::Terran_Bunker ||
      demand_[ChBuild].unit == BWAPI::UnitTypes::Terran_Comsat_Station ||
      turretNeedForBases;
  const bool armyPriorityMode =
      !defending && !needUrgentSupply && (ownCombatProd >= 3) &&
      (b.armySupply < 28.0 || (self->minerals() - pendM) < 350);

  const double expandMinArmy = (ownDepots >= 3) ? 32.0 : ((ownDepots >= 2) ? 16.0 : 8.0);
  if (!defending && !needUrgentSupply && !protectFirstTroops && !needSupplyBuild && !naturalDefense &&
      b.armySupply >= expandMinArmy && hasDemand_[ChExpand] && !b.expansionSites.empty())
  {
    const Demand& ed = demand_[ChExpand];
    if (ed.kind == DemandKind::BuildStructure && ed.unit.isValid() && rt.prereqsMet(ed.unit))
    {
      const int expandNeed = std::max(ed.unit.mineralPrice(), static_cast<int>(ed.minMinerals + 0.5));
      if (frame >= nextActionFrame_[ChExpand] || self->minerals() - pendM < expandNeed)
      {
        expandReserveM = expandNeed;
        trainReserveM += expandNeed;
      }
    }
  }

  if (needSupplyBuild)
  {
    trainReserveM += demand_[ChBuild].unit.mineralPrice();
  }
  else if ((!defending || (naturalDefense && b.armySupply >= 8)) &&
           !needUrgentSupply && expandReserveM == 0 && b.workers >= 10 &&
           hasDemand_[ChBuild] && (buildIsEssential || !armyPriorityMode))
  {
    const Demand& bd = demand_[ChBuild];
    if (bd.kind == DemandKind::BuildStructure && bd.unit.isValid() && rt.prereqsMet(bd.unit))
    {
      const int bm = bd.unit.mineralPrice();
      const int bg = bd.unit.gasPrice();
      const bool gasReadySoon = (bg == 0 || self->gas() + 30 >= bg);
      const bool alreadyCanAfford = (self->minerals() >= bm && self->gas() >= bg);
      if (gasReadySoon && !(alreadyCanAfford && frame < nextActionFrame_[ChBuild]))
      {
        buildReserveM = bm;
        buildReserveG = bg;
        if (!protectFirstTroops)
        {
          trainReserveM += bm;
          trainReserveG += bg;
        }
      }
    }
  }

  // Reserve just the next gas purchase. Otherwise a Dragoon can consume every
  // 50 gas before even reaching the building reservation threshold.
  const bool airOpening = !defending && b.armySupply >= 8.0 &&
      b.countAll(BWAPI::UnitTypes::Protoss_Gateway) >= 4;
  const bool needObserver = airOpening && b.countAll(BWAPI::UnitTypes::Protoss_Observer) == 0;
  const bool needCorsairs = airOpening && b.enemyHasZerg && b.countAll(BWAPI::UnitTypes::Protoss_Corsair) < 2;
  const auto trainType = demand_[ChTrain].unit;
  const auto priority = rt.priorityProduction_;
  const bool priorityTrain = hasDemand_[ChTrain] &&
      ((priority != BWAPI::UnitTypes::None && trainType == priority) ||
       (rt.arbiterGasReserve_ && trainType == BWAPI::UnitTypes::Protoss_Arbiter));
  const int savedGas = priority == BWAPI::UnitTypes::None ? rt.arbiterGasReserve_ : priority.gasPrice();
  const bool airFirst = hasDemand_[ChTrain] && !needSupplyBuild && !naturalDefense &&
      demand_[ChBuild].label != "ensureGas" && expandReserveM == 0 &&
      ((needObserver && trainType == BWAPI::UnitTypes::Protoss_Observer) ||
       (needCorsairs && trainType == BWAPI::UnitTypes::Protoss_Corsair));
  if (airOpening && b.gasWorkers > 0)
  {
    const bool addingStargate = hasDemand_[ChBuild] && buildType == BWAPI::UnitTypes::Protoss_Stargate &&
        b.countAll(buildType) < 2;
    int nextGas = (firstTechBuilding || addingStargate) ? buildType.gasPrice() : 0;
    if (needObserver && b.countDone(BWAPI::UnitTypes::Protoss_Observatory) &&
        rt.hasIdleProducerFor(BWAPI::UnitTypes::Protoss_Observer))
      nextGas = std::max(nextGas, BWAPI::UnitTypes::Protoss_Observer.gasPrice());
    if (needCorsairs && rt.hasIdleProducerFor(BWAPI::UnitTypes::Protoss_Corsair))
      nextGas = std::max(nextGas, BWAPI::UnitTypes::Protoss_Corsair.gasPrice());
    buildReserveG = std::max(buildReserveG, nextGas);
    trainReserveG = std::max(trainReserveG, nextGas);
  }

  // Start the opening upgrades while saving for the Nexus. Already assigned
  // builders keep their escrow in tryResearch, and supply/defense still win.
  const auto upgrade = demand_[ChResearch].upgrade;
  const bool openingUpgrade = hasDemand_[ChResearch] && !protectFirstTroops && !needSupplyBuild &&
      !naturalDefense && (upgrade == BWAPI::UpgradeTypes::Singularity_Charge ||
          (upgrade == BWAPI::UpgradeTypes::Protoss_Ground_Weapons && !b.hasUpgrade(upgrade)));
  if (!defending && !needUrgentSupply && !protectFirstTroops && hasDemand_[ChResearch])
  {
    const Demand& rd = demand_[ChResearch];
    const bool reserveResearchM = openingUpgrade ||
        (expandReserveM == 0 && (b.armySupply >= 14.0 || (self->minerals() - pendM) >= 220));
    if (rd.tech != BWAPI::TechTypes::None && rd.tech != BWAPI::TechTypes::Unknown)
    {
      if (self->gas() + 30 >= rd.tech.gasPrice())
      {
        if (reserveResearchM) trainReserveM += rd.tech.mineralPrice();
        trainReserveG += rd.tech.gasPrice();
      }
    }
    else if (rd.upgrade != BWAPI::UpgradeTypes::None && rd.upgrade != BWAPI::UpgradeTypes::Unknown)
    {
      const int maxLvl = std::min(rd.upgrade.maxRepeats(), self->getMaxUpgradeLevel(rd.upgrade));
      const int lvl = self->getUpgradeLevel(rd.upgrade) + 1;
      const bool observerUpgrade = airOpening && b.gasWorkers > 0 &&
          (rd.upgrade == BWAPI::UpgradeTypes::Sensor_Array || rd.upgrade == BWAPI::UpgradeTypes::Gravitic_Boosters);
      const bool gasReadySoon = lvl <= maxLvl && self->gas() + 30 >= rd.upgrade.gasPrice(lvl);
      if (lvl <= maxLvl && (observerUpgrade || gasReadySoon))
      {
        if (reserveResearchM && gasReadySoon) trainReserveM += rd.upgrade.mineralPrice(lvl);
        if (observerUpgrade) trainReserveG = std::max(trainReserveG, rd.upgrade.gasPrice(lvl));
        else trainReserveG += rd.upgrade.gasPrice(lvl);
      }
    }
  }

  // Channel execution order:
  //   - Normal: worker -> expand -> build -> research -> train (early build & 2nd base pacing).
  //   - Army priority (3+ prod, army < 28 or tight minerals): worker -> train -> research -> expand -> build.
  //   - Defend: worker -> train -> build -> research (troops come out immediately; hold expand).
  static const int kNormalOrder[ChCount]       = { ChWorker, ChExpand, ChBuild, ChResearch, ChTrain };
  static const int kArmyPriorityOrder[ChCount] = { ChWorker, ChTrain, ChResearch, ChExpand, ChBuild };
  static const int kDefendOrder[ChCount]       = { ChWorker, ChTrain, ChBuild, ChResearch, ChExpand };
  const bool budgeted = priorityTrain && !needSupplyBuild && !naturalDefense && !expandReserveM;
  const bool useArmyFirst = airFirst || budgeted ||
                            (armyPriorityMode && !buildIsEssential && expandReserveM == 0);
  const int* order = defending ? kDefendOrder : (useArmyFirst ? kArmyPriorityOrder : kNormalOrder);
  for (int ci = 0; ci < ChCount; ++ci)
  {
    const int ch = order[ci];
    if (!hasDemand_[ch] || frame < nextActionFrame_[ch]) continue;
    if (needUrgentSupply && ch != ChWorker)
    {
      const bool isSupplyAction = (demand_[ch].label == "ensureSupply") || (demand_[ch].unit == supplyProvider);
      if (!isSupplyAction) continue;
    }
    if ((defending || naturalDefense) && ch == ChExpand) continue;
    if (ch == ChBuild && savedGas && buildType.gasPrice() > 0 &&
        buildType != BWAPI::UnitTypes::Protoss_Arbiter_Tribunal &&
        self->gas() - pendG < buildType.gasPrice() + savedGas) continue;
    if (!defending && ch == ChBuild && expandReserveM > 0 && demand_[ch].label != "ensureSupply")
    {
      const int reqM = demand_[ch].unit.isValid() ? demand_[ch].unit.mineralPrice() : 0;
      if (self->minerals() - pendM - expandReserveM < reqM) continue;
    }
    if (!defending && ch == ChBuild && armyPriorityMode && !buildIsEssential)
    {
      const int reqM = demand_[ch].unit.isValid() ? demand_[ch].unit.mineralPrice() : 0;
      const int cushion = (b.armySupply < 22.0) ? 120 : 60;
      if (self->minerals() - pendM < reqM + cushion) continue;
    }
    const bool protectBuild = !defending && !openingUpgrade &&
        (expandReserveM > 0 || buildReserveM > 0 || buildReserveG > 0);
    if (ch == ChResearch && (protectBuild || savedGas))
    {
      int reqM = 0, reqG = 0;
      const Demand& rd = demand_[ChResearch];
      if (rd.tech != BWAPI::TechTypes::None && rd.tech != BWAPI::TechTypes::Unknown)
      {
        reqM = rd.tech.mineralPrice();
        reqG = rd.tech.gasPrice();
      }
      else if (rd.upgrade != BWAPI::UpgradeTypes::None && rd.upgrade != BWAPI::UpgradeTypes::Unknown)
      {
        const int maxLvl = std::min(rd.upgrade.maxRepeats(), self->getMaxUpgradeLevel(rd.upgrade));
        const int lvl = self->getUpgradeLevel(rd.upgrade) + 1;
        if (lvl <= maxLvl)
        {
          reqM = rd.upgrade.mineralPrice(lvl);
          reqG = rd.upgrade.gasPrice(lvl);
        }
      }
      const bool arbiterTech = rd.tech == BWAPI::TechTypes::Stasis_Field || rd.tech == BWAPI::TechTypes::Recall;
      if (!arbiterTech && savedGas && reqG && self->gas() - pendG < savedGas + reqG) continue;
      if (protectBuild && (self->minerals() - pendM - expandReserveM - buildReserveM < reqM ||
          (!arbiterTech && self->gas() - pendG - buildReserveG < reqG))) continue;
    }
    // Saving for a Nexus, tech building and upgrade at once can idle the
    // first Nexus for minutes. Keep growing until the main has a mineral line.
    // tryTrain still deducts every build already assigned to a Probe.
    const bool growMain = ch == ChTrain && demand_[ch].unit == BWAPI::UnitTypes::Protoss_Probe &&
        b.workers < 18 && b.countAll(BWAPI::UnitTypes::Protoss_Cybernetics_Core) > 0 &&
        !needSupplyBuild && !needUrgentSupply && !defending && !naturalDefense;
    const int resM = (ch == ChTrain && !growMain && !airFirst && !budgeted) ? trainReserveM : 0;
    const int resG = (ch == ChTrain && !growMain && !airFirst && !priorityTrain &&
                      (!(airOpening || savedGas) || trainType.gasPrice() > 0))
                     ? std::max(savedGas, trainReserveG) : 0;
    if (tryExecute(rt, demand_[ch], resM, resG))
    {
      hasDemand_[ch] = false;
      demand_[ch] = Demand();
      nextActionFrame_[ch] = frame + kActionGap;
    }
    else
    {
      const bool fastRetry = (ch == ChBuild) && rt.raceStrategy().shouldFastRetryBuild(rt, demand_[ch]);
      nextActionFrame_[ch] = frame + (fastRetry ? 1 : kFailGap);
    }
  }

  for (int ch = 0; ch < ChCount; ++ch)
  {
    rt.channelDebug[ch].active = hasDemand_[ch];
    rt.channelDebug[ch].label = hasDemand_[ch] ? demand_[ch].label : std::string();
    rt.channelDebug[ch].nextFrame = nextActionFrame_[ch];
  }

  const std::string key = b.order.kind + "|" + b.order.target + "|" +
                          std::to_string(static_cast<int>(b.order.minArmySupply + 0.5));
  if (key != lastOrderKey_)
  {
    lastOrderKey_ = key;
    nextOrderFrame_ = 0;
    rt.recordEvent("order: " + key);
  }
  if (!b.order.kind.empty() && b.order.kind != "none" && frame >= nextOrderFrame_)
  {
    if (b.armySupply + 1e-6 >= b.order.minArmySupply)
    {
      nextOrderFrame_ = frame + kOrderGap;
      issueArmyOrder(rt, b.order);
    }
  }

  // Race-specialized base maintenance (12f) and unit micro (4f for crisp Vulture kiting).
  if (frame % 12 == 0) rt.raceStrategy().maintainBase(rt);
  if (frame % 4 == 0) rt.raceStrategy().microSpecialUnits(rt);
  if (frame % 6 == 0 && self->getRace() == BWAPI::Races::Protoss)
    protossGround::disengage(rt);
  if (frame % 8 == 0 && self->getRace() == BWAPI::Races::Protoss)
    protossGround::focusFire(rt);

  // Keep idle workers mining & evenly split across mineral patches (every 6 frames).
  if (frame % 12 == 0) manageOpeningScouts(rt);
  if (frame % 6 == 0) manageEmergencyWorkerDefense(rt);
  if (frame % 6 == 0) manageWorkers(rt);
}

// Pro-style emergency worker pull & path-delay body-blocking:
// When ground enemies raid a base and our local defenders are outnumbered, pull 1/3 (moderate)
// to 1/2 (severe) of healthy local mineral workers to step into the enemy walking path, delay
// and surround melee threats, mineral-walk escape at HP <= 20, and return once cleared.
void manageEmergencyWorkerDefense(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;

  const BWAPI::Unitset& minerals = BWAPI::Broodwar->getMinerals();
  std::vector<BWAPI::Unit> depots;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->getType().isResourceDepot() && u->isCompleted())
      depots.push_back(u);
  }
  if (depots.empty())
  {
    rt.militiaWorkerIds_.clear();
    return;
  }

  auto sendBackToMinerals = [&](BWAPI::Unit w)
  {
    if (!w || !w->exists()) return;
    BWAPI::Unit bestNear = nullptr;
    int bestNearD = 0x7fffffff;
    BWAPI::Unit bestAny = nullptr;
    int bestAnyD = 0x7fffffff;
    for (auto& m : minerals)
    {
      if (!m || !m->exists() || m->getResources() <= 0) continue;
      if (!w->hasPath(m)) continue;
      const int dw = w->getDistance(m);
      if (dw < bestAnyD) { bestAnyD = dw; bestAny = m; }
      for (size_t i = 0; i < depots.size(); ++i)
      {
        if (depots[i]->getDistance(m) <= 384 && dw < bestNearD)
        {
          bestNearD = dw;
          bestNear = m;
        }
      }
    }
    BWAPI::Unit pick = bestNear ? bestNear : bestAny;
    if (pick && rt.allowAction(ApmPriority::Standard) && w->gather(pick))
      rt.commitAction();
  };

  auto isReservedNonMilitia = [&](int wid) -> bool
  {
    if (wid == rt.rescueProbeId_) return true;
    for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
      if (rt.pendingBuilds_[i].workerId == wid) return true;
    for (size_t i = 0; i < rt.openingScouts_.size(); ++i)
      if (rt.openingScouts_[i].workerId == wid) return true;
    return false;
  };

  // Find the most threatened completed depot.
  BWAPI::Unit threatDepot = nullptr;
  int mostThreats = 0;
  for (size_t di = 0; di < depots.size(); ++di)
  {
    const BWAPI::Position dp = depots[di]->getPosition();
    int cnt = 0;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isFlyer() || et.isBuilding() || et.isBeacon() || et.isSpecialBuilding()) continue;
        if (et.isWorker() && !eu->isAttacking()) continue;
        if (eu->getDistance(dp) <= 16 * 32) ++cnt;
      }
    }
    if (cnt > mostThreats)
    {
      mostThreats = cnt;
      threatDepot = depots[di];
    }
  }

  std::vector<BWAPI::Unit> baseThreats;
  double enemyGroundSupply = 0.0;
  double localArmySupply = 0.0;
  BWAPI::Position threatDepotPos = BWAPI::Positions::None;

  if (threatDepot)
  {
    threatDepotPos = threatDepot->getPosition();
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isFlyer() || et.isBuilding() || et.isBeacon() || et.isSpecialBuilding()) continue;
        if (et.isWorker() && !eu->isAttacking()) continue;
        if (eu->getDistance(threatDepotPos) > 18 * 32) continue;
        baseThreats.push_back(eu);
        enemyGroundSupply += std::max(0.5, static_cast<double>(et.supplyRequired()) * 0.5);
      }
    }
    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists() || !f->isCompleted()) continue;
      const BWAPI::UnitType ft = f->getType();
      if (f->getDistance(threatDepotPos) > 18 * 32) continue;
      if (ft == BWAPI::UnitTypes::Protoss_Photon_Cannon && f->isPowered())
        localArmySupply += 3.0;
      if (ft == BWAPI::UnitTypes::Protoss_Corsair || ft == BWAPI::UnitTypes::Protoss_Observer ||
          ft == BWAPI::UnitTypes::Protoss_Shuttle) continue;
      if (ft == BWAPI::UnitTypes::Terran_Bunker && !f->getLoadedUnits().empty())
      {
        localArmySupply += 1.5 * static_cast<double>(f->getLoadedUnits().size());
        continue;
      }
      if (ft.isWorker() || ft.isBuilding() || ft.isAddon() || f->isLoaded()) continue;
      if (ft.supplyRequired() <= 0) continue;
      localArmySupply += static_cast<double>(ft.supplyRequired()) * 0.5;
    }
  }

  const bool threatActive = !baseThreats.empty() && enemyGroundSupply >= 1.5;
  const bool needPull = threatActive &&
                        (localArmySupply < enemyGroundSupply * 1.15 ||
                         (localArmySupply < 4.0 && enemyGroundSupply >= 2.0));
  const bool safeToRelease = !threatActive ||
                             (localArmySupply >= enemyGroundSupply * 1.4 && localArmySupply >= 6.0);

  if (safeToRelease)
  {
    if (!rt.militiaWorkerIds_.empty())
    {
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isWorker()) continue;
        if (rt.militiaWorkerIds_.find(u->getID()) != rt.militiaWorkerIds_.end())
          sendBackToMinerals(u);
      }
      rt.militiaWorkerIds_.clear();
      rt.recordEvent("militia: threat cleared, workers returning to minerals");
    }
    return;
  }

  // Prune dead or critically wounded militia workers (mineral-walk escape at HP <= 20).
  std::map<int, BWAPI::Unit> unitById;
  for (auto& u : self->getUnits())
    if (u && u->exists()) unitById[u->getID()] = u;

  for (std::set<int>::iterator it = rt.militiaWorkerIds_.begin(); it != rt.militiaWorkerIds_.end(); )
  {
    const std::map<int, BWAPI::Unit>::iterator ui = unitById.find(*it);
    if (ui == unitById.end())
    {
      it = rt.militiaWorkerIds_.erase(it);
      continue;
    }
    if (ui->second->getHitPoints() <= 20)
    {
      sendBackToMinerals(ui->second);
      it = rt.militiaWorkerIds_.erase(it);
      continue;
    }
    ++it;
  }

  // Build healthy local mineral worker pool (includes currently active militia).
  std::vector<BWAPI::Unit> localPool;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
    if (u->getHitPoints() < 25) continue;
    if (u->isConstructing() || u->isRepairing() || u->isGatheringGas() || u->isCarryingGas()) continue;
    if (isReservedNonMilitia(u->getID())) continue;
    if (u->getDistance(threatDepotPos) > 18 * 32) continue;
    localPool.push_back(u);
  }

  const int localPoolSize = static_cast<int>(localPool.size());
  if (needPull && localPoolSize >= 5)
  {
    const bool severe = (enemyGroundSupply > localArmySupply * 1.8) || (localArmySupply < 2.0);
    const int wantCount = severe
                              ? std::max(3, std::min(12, localPoolSize / 2))
                              : std::max(2, std::min(8, localPoolSize / 3));
    const size_t beforeCount = rt.militiaWorkerIds_.size();
    while (static_cast<int>(rt.militiaWorkerIds_.size()) < wantCount)
    {
      BWAPI::Unit bestW = nullptr;
      int bestScore = 0x7fffffff;
      for (size_t i = 0; i < localPool.size(); ++i)
      {
        BWAPI::Unit w = localPool[i];
        if (rt.militiaWorkerIds_.find(w->getID()) != rt.militiaWorkerIds_.end()) continue;
        int score = (w->isCarryingMinerals() ? 500 : 0) - w->getHitPoints() * 4 +
                    w->getDistance(baseThreats[0]);
        if (score < bestScore) { bestScore = score; bestW = w; }
      }
      if (!bestW) break;
      rt.militiaWorkerIds_.insert(bestW->getID());
    }
    if (beforeCount == 0 && !rt.militiaWorkerIds_.empty())
    {
      rt.recordEvent("militia: pulled " + std::to_string(rt.militiaWorkerIds_.size()) +
                     "/" + std::to_string(localPoolSize) + " workers to body-block raid");
    }
  }

  if (rt.militiaWorkerIds_.empty()) return;

  // Choose highest-priority ground threat (prefer melee threats that can be path-delayed).
  BWAPI::Unit targetThreat = nullptr;
  int bestThreatScore = 0x7fffffff;
  for (size_t i = 0; i < baseThreats.size(); ++i)
  {
    BWAPI::Unit eu = baseThreats[i];
    const BWAPI::UnitType et = eu->getType();
    const bool isMelee = (et == BWAPI::UnitTypes::Protoss_Zealot ||
                          et == BWAPI::UnitTypes::Zerg_Zergling ||
                          et == BWAPI::UnitTypes::Protoss_Dark_Templar ||
                          et == BWAPI::UnitTypes::Terran_Firebat);
    const int sc = eu->getDistance(threatDepotPos) - (isMelee ? 400 : 0);
    if (sc < bestThreatScore) { bestThreatScore = sc; targetThreat = eu; }
  }
  if (!targetThreat) return;

  // Find friendly ranged/bunker anchor to interpose workers between enemy and defenders.
  BWAPI::Position shieldPos = threatDepotPos;
  int bestShieldDist = 14 * 32 + 1;
  for (auto& f : self->getUnits())
  {
    if (!f || !f->exists() || !f->isCompleted() || f->isLoaded()) continue;
    const BWAPI::UnitType ft = f->getType();
    const bool isRangedDef =
        (ft == BWAPI::UnitTypes::Terran_Bunker ||
         ft == BWAPI::UnitTypes::Terran_Marine ||
         ft == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
         ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
         ft == BWAPI::UnitTypes::Terran_Goliath ||
         ft == BWAPI::UnitTypes::Protoss_Dragoon ||
         ft == BWAPI::UnitTypes::Zerg_Hydralisk);
    if (!isRangedDef) continue;
    const int dd = f->getDistance(targetThreat);
    if (dd < bestShieldDist) { bestShieldDist = dd; shieldPos = f->getPosition(); }
  }

  const int mapPxW = BWAPI::Broodwar->mapWidth() * 32;
  const int mapPxH = BWAPI::Broodwar->mapHeight() * 32;
  auto computeBlockPos = [&](BWAPI::Unit threat) -> BWAPI::Position
  {
    const BWAPI::Position tp = threat->getPosition();
    double vx = static_cast<double>(shieldPos.x - tp.x);
    double vy = static_cast<double>(shieldPos.y - tp.y);
    const double vl = std::sqrt(vx * vx + vy * vy);
    if (vl > 1.0) { vx /= vl; vy /= vl; }
    else { vx = 1.0; vy = 0.0; }
    const int bx = std::max(64, std::min(mapPxW - 64, tp.x + static_cast<int>(vx * (1.25 * 32.0))));
    const int by = std::max(64, std::min(mapPxH - 64, tp.y + static_cast<int>(vy * (1.25 * 32.0))));
    return BWAPI::Position(bx, by);
  };

  int microIssued = 0;
  for (std::set<int>::const_iterator it = rt.militiaWorkerIds_.begin();
       it != rt.militiaWorkerIds_.end() && microIssued < 6; ++it)
  {
    const std::map<int, BWAPI::Unit>::iterator ui = unitById.find(*it);
    if (ui == unitById.end()) continue;
    BWAPI::Unit w = ui->second;
    if (w->isAttackFrame() || w->isStartingAttack()) continue;

    BWAPI::Unit threat = targetThreat;
    if (w->getDistance(targetThreat) > 6 * 32)
    {
      int bestD = 0x7fffffff;
      for (size_t i = 0; i < baseThreats.size(); ++i)
      {
        const int dd = w->getDistance(baseThreats[i]);
        if (dd < bestD) { bestD = dd; threat = baseThreats[i]; }
      }
    }

    const BWAPI::Position wp = w->getPosition();
    const BWAPI::Position tp = threat->getPosition();
    const BWAPI::Position blockPos = computeBlockPos(threat);
    const double dot = static_cast<double>(wp.x - tp.x) * static_cast<double>(shieldPos.x - tp.x) +
                       static_cast<double>(wp.y - tp.y) * static_cast<double>(shieldPos.y - tp.y);
    const bool inFront = (dot > 0.0) && (w->getDistance(threat) <= static_cast<int>(2.2 * 32));

    if (!inFront && w->getDistance(blockPos) > static_cast<int>(1.2 * 32))
    {
      if (w->getOrder() != BWAPI::Orders::Move ||
          !w->getOrderTargetPosition().isValid() ||
          w->getOrderTargetPosition().getDistance(blockPos) > 24)
      {
        if (rt.allowAction(ApmPriority::Micro) && w->move(blockPos))
        {
          rt.commitAction();
          ++microIssued;
        }
      }
    }
    else if (w->getGroundWeaponCooldown() == 0)
    {
      if (w->getOrder() != BWAPI::Orders::AttackUnit || w->getOrderTarget() != threat)
      {
        if (rt.allowAction(ApmPriority::Micro) && w->attack(threat))
        {
          rt.commitAction();
          ++microIssued;
        }
      }
    }
    else if (w->getDistance(blockPos) > 32 && w->getOrder() != BWAPI::Orders::Move)
    {
      if (rt.allowAction(ApmPriority::Micro) && w->move(blockPos))
      {
        rt.commitAction();
        ++microIssued;
      }
    }
  }
}

// Dispatches opening worker scouts (1 at 7 workers; 2nd at 10 workers on >6-player maps)
// sweeping opposite polar arcs around the map center until an enemy building is confirmed,
// then pulls the scout cleanly back to mineral mining.
void manageOpeningScouts(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const PlayerState& b = rt.bb();
  const int startCount = static_cast<int>(b.allStartLocations.size());

  int wantScouts = 0;
  if (!rt.enemyBaseConfirmed_ && startCount >= 2)
  {
    if (b.workers >= 7) wantScouts = 1;
    if (startCount > 6 && b.workers >= 10) wantScouts = 2;
  }

  // 1) Dispatch new opening scout(s) if needed.
  while (rt.scoutCountDispatched_ < wantScouts && !rt.enemyBaseConfirmed_)
  {
    const double mapCx = BWAPI::Broodwar->mapWidth() * 0.5;
    const double mapCy = BWAPI::Broodwar->mapHeight() * 0.5;
    const double selfAngle = b.selfBase.isValid()
                                 ? std::atan2(static_cast<double>(b.selfBase.y) - mapCy,
                                              static_cast<double>(b.selfBase.x) - mapCx)
                                 : 0.0;
    const double kTwoPi = 6.283185307179586;

    struct StartCand { BWAPI::TilePosition tp; double delta; };
    std::vector<StartCand> cands;
    for (size_t i = 0; i < b.allStartLocations.size(); ++i)
    {
      const BWAPI::TilePosition& tp = b.allStartLocations[i];
      if (!tp.isValid()) continue;
      if (b.selfBase.isValid() && tileDist(tp, b.selfBase) < 12.0) continue;
      if (b.allyExists && b.allyBase.isValid() && tileDist(tp, b.allyBase) < 12.0) continue;
      if (BWAPI::Broodwar->isExplored(tp)) continue;
      double d = std::atan2(static_cast<double>(tp.y) - mapCy,
                            static_cast<double>(tp.x) - mapCx) - selfAngle;
      while (d < 0.0) d += kTwoPi;
      while (d >= kTwoPi) d -= kTwoPi;
      cands.push_back(StartCand{ tp, d });
    }
    if (cands.empty()) break;

    std::sort(cands.begin(), cands.end(), [](const StartCand& a, const StartCand& c) {
      return a.delta < c.delta;
    });
    // Scout #2 sweeps the opposite arc so both halves of a 7/8-player map are covered quickly.
    if (rt.scoutCountDispatched_ == 1)
      std::reverse(cands.begin(), cands.end());

    const BWAPI::Position firstTarget = baseCenter(cands[0].tp);
    BWAPI::Unit picked = nullptr;
    int bestScore = 0x7fffffff;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (!u->getType().isWorker() || !u->isCompleted()) continue;
      if (u->isConstructing() || u->isRepairing() || u->isGatheringGas() || u->isCarryingGas()) continue;
      if (isWorkerReserved(rt, u->getID())) continue;
      const bool avail = u->isIdle() || u->isGatheringMinerals() || u->isCarryingMinerals();
      if (!avail) continue;

      int tierBase = 300000;
      if (u->isCarryingMinerals()) tierBase = 300000;
      else if (u->isIdle()) tierBase = 0;
      else tierBase = 100000 + (u->getOrder() == BWAPI::Orders::MiningMinerals ? 2000 : 0);

      const int score = tierBase + u->getDistance(firstTarget);
      if (score < bestScore)
      {
        bestScore = score;
        picked = u;
      }
    }
    if (!picked) break;

    Runtime::OpeningScout sc;
    sc.workerId = picked->getID();
    sc.route.reserve(cands.size());
    for (size_t i = 0; i < cands.size(); ++i) sc.route.push_back(cands[i].tp);
    sc.routeIdx = 0;
    sc.returning = false;
    rt.openingScouts_.push_back(sc);
    ++rt.scoutCountDispatched_;
    rt.logLine("scout: dispatched opening scout #" + std::to_string(rt.scoutCountDispatched_) +
               " worker#" + std::to_string(picked->getID()) +
               " (workers=" + std::to_string(b.workers) + ", starts=" + std::to_string(startCount) + ")");
  }

  // 2) Drive active scouts along their arc, returning home once enemy is found or HP is low.
  const BWAPI::Position home = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;
  for (size_t i = 0; i < rt.openingScouts_.size(); )
  {
    Runtime::OpeningScout& sc = rt.openingScouts_[i];
    BWAPI::Unit u = nullptr;
    for (auto& cand : self->getUnits())
    {
      if (cand && cand->exists() && cand->getID() == sc.workerId) { u = cand; break; }
    }
    if (!u)
    {
      rt.openingScouts_.erase(rt.openingScouts_.begin() + static_cast<std::ptrdiff_t>(i));
      continue;
    }

    if (!sc.returning && (rt.enemyBaseConfirmed_ || u->getHitPoints() <= 25 || sc.routeIdx >= sc.route.size()))
      sc.returning = true;

    if (sc.returning)
    {
      if (!home.isValid() || u->getDistance(home) <= 12 * 32)
      {
        rt.openingScouts_.erase(rt.openingScouts_.begin() + static_cast<std::ptrdiff_t>(i));
        continue;
      }
      if (u->getOrder() != BWAPI::Orders::Move || u->getOrderTargetPosition().getDistance(home) > 5 * 32)
      {
        if (rt.allowAction(ApmPriority::Standard) && u->move(home))
          rt.commitAction();
      }
      ++i;
      continue;
    }

    while (sc.routeIdx < sc.route.size())
    {
      const BWAPI::TilePosition& tp = sc.route[sc.routeIdx];
      if (BWAPI::Broodwar->isExplored(tp) || u->getDistance(baseCenter(tp)) <= 6 * 32)
        ++sc.routeIdx;
      else
        break;
    }
    if (sc.routeIdx >= sc.route.size())
    {
      sc.returning = true;
      ++i;
      continue;
    }

    const BWAPI::Position wp = baseCenter(sc.route[sc.routeIdx]);
    if (u->getOrder() != BWAPI::Orders::Move || u->getOrderTargetPosition().getDistance(wp) > 4 * 32)
    {
      if (rt.allowAction(ApmPriority::Standard) && u->move(wp))
        rt.commitAction();
    }
    ++i;
  }
}

// Assigns every idle worker to mine (or return cargo first), balancing workers across mineral
// patches (least-occupied crystal first, updated in-loop so opening 4 workers split cleanly to
// 4 different crystals on frame 0 and later workers saturate evenly at 2 per patch).
void manageWorkers(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;

  std::vector<BWAPI::Unit> depots;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->getType().isResourceDepot() && u->isCompleted())
      depots.push_back(u);
  }

  std::map<int, int> assignedCount;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
    if (u->isIdle() || u->isConstructing() || u->isRepairing()) continue;
    const BWAPI::Order ord = u->getOrder();
    if (u->isGatheringMinerals() || ord == BWAPI::Orders::MoveToMinerals ||
        ord == BWAPI::Orders::WaitForMinerals || ord == BWAPI::Orders::MiningMinerals)
    {
      BWAPI::Unit tgt = u->getOrderTarget();
      if (!tgt || !tgt->exists()) tgt = u->getTarget();
      if (tgt && tgt->exists() && tgt->getType().isMineralField())
        assignedCount[tgt->getID()] += 1;
    }
  }

  const BWAPI::Unitset& minerals = BWAPI::Broodwar->getMinerals();

  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    if (!u->getType().isWorker()) continue;
    if (!u->isCompleted() || u->isConstructing() || u->isRepairing()) continue;
    if (isWorkerReserved(rt, u->getID())) continue;
    if (!u->isIdle()) continue;

    if (u->isCarryingMinerals() || u->isCarryingGas())
    {
      if (!rt.allowAction(ApmPriority::Standard)) break;
      if (u->returnCargo()) rt.commitAction();
      continue;
    }

    BWAPI::Unit bestNearDepot = nullptr;
    int bestNearScore = 0x7fffffff;
    BWAPI::Unit bestAny = nullptr;
    int bestAnyScore = 0x7fffffff;

    for (auto& m : minerals)
    {
      if (!m || !m->exists() || m->getResources() <= 0) continue;
      if (!u->hasPath(m)) continue;
      const int cnt = assignedCount[m->getID()];
      const int dw = u->getDistance(m);
      const int anyScore = cnt * 2000 + dw;
      if (anyScore < bestAnyScore)
      {
        bestAnyScore = anyScore;
        bestAny = m;
      }
      for (size_t i = 0; i < depots.size(); ++i)
      {
        const int dd = depots[i]->getDistance(m);
        if (dd <= 384)
        {
          const int score = cnt * 2000 + u->getDistance(depots[i]) + dw;
          if (score < bestNearScore)
          {
            bestNearScore = score;
            bestNearDepot = m;
          }
        }
      }
    }

    BWAPI::Unit pick = bestNearDepot ? bestNearDepot : bestAny;
    if (pick)
    {
      if (!rt.allowAction(ApmPriority::Standard)) break;
      if (u->gather(pick))
      {
        rt.commitAction();
        assignedCount[pick->getID()] += 1;
      }
    }
    else if (rt.bb().selfBase.isValid())
    {
      if (!rt.allowAction(ApmPriority::Standard)) break;
      if (u->move(baseCenter(rt.bb().selfBase))) rt.commitAction();
    }
  }

  // Dynamic gas-to-mineral flexing AND per-refinery overcrowding guard (max 3 per refinery):
  //   1) Pull workers off depleted refineries (when gas >= 200) or when gas is oversupplied.
  //   2) Rebalance any refinery that accumulated > 3 gas SCVs (e.g. 2nd-base SCVs walking to Main).
  {
    std::vector<BWAPI::Unit> activeRefs;
    std::map<int, int> refCount;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->getType().isRefinery() || !u->isCompleted()) continue;
      if (rt.bb().gas >= 200 && u->getResources() <= 0) continue;
      activeRefs.push_back(u);
      refCount[u->getID()] = 0;
    }
    const int gasCap = rt.effectiveGasWorkerCap(static_cast<int>(activeRefs.size()), 3.0);

    BWAPI::Unit depletedGasWorker = nullptr;
    BWAPI::Unit flexEmptyWorker = nullptr;
    BWAPI::Unit flexAnyWorker = nullptr;
    std::map<int, BWAPI::Unit> refWorkerEmpty;
    std::map<int, BWAPI::Unit> refWorkerAny;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
      if (!(u->isGatheringGas() || u->isCarryingGas())) continue;
      BWAPI::Unit tgt = u->getOrderTarget();
      if (!tgt || !tgt->exists()) tgt = u->getTarget();
      BWAPI::Unit attrRef = nullptr;
      if (tgt && tgt->exists() && tgt->getType().isRefinery())
      {
        attrRef = tgt;
      }
      else if (!activeRefs.empty())
      {
        int bd = 0x7fffffff;
        for (size_t ri = 0; ri < activeRefs.size(); ++ri)
        {
          const int dd = u->getDistance(activeRefs[ri]);
          if (dd < bd) { bd = dd; attrRef = activeRefs[ri]; }
        }
      }
      if (attrRef) refCount[attrRef->getID()] += 1;

      if (u->isConstructing() || u->isRepairing() || isWorkerReserved(rt, u->getID())) continue;
      if (rt.bb().gas >= 200 && tgt && tgt->exists() && tgt->getType().isRefinery() &&
          tgt->getResources() <= 0 && !depletedGasWorker)
      {
        depletedGasWorker = u;
      }
      if (attrRef)
      {
        const int rid = attrRef->getID();
        if (!u->isCarryingGas() && refWorkerEmpty.find(rid) == refWorkerEmpty.end())
          refWorkerEmpty[rid] = u;
        if (refWorkerAny.find(rid) == refWorkerAny.end())
          refWorkerAny[rid] = u;
      }
      if (!u->isCarryingGas() && !flexEmptyWorker) flexEmptyWorker = u;
      if (!flexAnyWorker) flexAnyWorker = u;
    }

    auto sendWorkerToMinerals = [&](BWAPI::Unit w, const char* tag)
    {
      if (!w) return;
      if (w->isCarryingGas())
      {
        if (rt.allowAction(ApmPriority::Standard) && w->returnCargo())
        {
          rt.commitAction();
          rt.recordEvent(std::string("cmd: ") + tag + " worker#" + std::to_string(w->getID()) +
                         " returnCargo -> minerals");
        }
        return;
      }
      BWAPI::Unit bestNear = nullptr;
      int bestNearScore = 0x7fffffff;
      BWAPI::Unit bestAny = nullptr;
      int bestAnyScore = 0x7fffffff;
      for (auto& m : minerals)
      {
        if (!m || !m->exists() || m->getResources() <= 0) continue;
        if (!w->hasPath(m)) continue;
        const int cnt = assignedCount[m->getID()];
        const int dw = w->getDistance(m);
        const int anyScore = cnt * 2000 + dw;
        if (anyScore < bestAnyScore) { bestAnyScore = anyScore; bestAny = m; }
        for (size_t i = 0; i < depots.size(); ++i)
        {
          if (depots[i]->getDistance(m) <= 384)
          {
            const int score = cnt * 2000 + w->getDistance(depots[i]) + dw;
            if (score < bestNearScore) { bestNearScore = score; bestNear = m; }
          }
        }
      }
      BWAPI::Unit pick = bestNear ? bestNear : bestAny;
      if (pick && rt.allowAction(ApmPriority::Standard) && w->gather(pick))
      {
        rt.commitAction();
        rt.recordEvent(std::string("cmd: ") + tag + " worker#" + std::to_string(w->getID()) + " -> minerals");
      }
    };

    // Check for an overcrowded refinery (> 3 workers assigned).
    BWAPI::Unit crowdedWorker = nullptr;
    for (size_t ri = 0; ri < activeRefs.size(); ++ri)
    {
      const int rid = activeRefs[ri]->getID();
      if (refCount[rid] > 3)
      {
        if (refWorkerEmpty.find(rid) != refWorkerEmpty.end()) crowdedWorker = refWorkerEmpty[rid];
        else if (refWorkerAny.find(rid) != refWorkerAny.end()) crowdedWorker = refWorkerAny[rid];
        if (crowdedWorker) break;
      }
    }

    const bool needFlex = (rt.bb().gasWorkers > gasCap) &&
                          ((gasCap == 0 && rt.bb().gas >= 120) ||
                           rt.bb().gas >= 450 ||
                           rt.bb().mineralWorkers < 5);
    if (depletedGasWorker)
    {
      sendWorkerToMinerals(depletedGasWorker, "flex gas");
    }
    else if (crowdedWorker)
    {
      BWAPI::Unit underRef = nullptr;
      if (rt.bb().gasWorkers <= gasCap && !crowdedWorker->isCarryingGas())
      {
        int lowestCnt = 3;
        for (size_t ri = 0; ri < activeRefs.size(); ++ri)
        {
          const int cnt = refCount[activeRefs[ri]->getID()];
          if (cnt < lowestCnt && crowdedWorker->hasPath(activeRefs[ri]))
          {
            lowestCnt = cnt;
            underRef = activeRefs[ri];
          }
        }
      }
      if (underRef && rt.allowAction(ApmPriority::Standard) && crowdedWorker->gather(underRef))
      {
        rt.commitAction();
        rt.recordEvent("cmd: rebalance overcrowded gas worker#" + std::to_string(crowdedWorker->getID()) +
                       " -> ref#" + std::to_string(underRef->getID()));
      }
      else
      {
        sendWorkerToMinerals(crowdedWorker, "rebalance overcrowded gas");
      }
    }
    else if (needFlex)
    {
      sendWorkerToMinerals(flexEmptyWorker ? flexEmptyWorker : flexAnyWorker, "flex gas");
    }
  }

  // Multi-base worker transfers:
  //   Phase A (every 24f): Burst up to 4 pre-built surplus workers from Main/saturated bases
  //     directly onto separate mineral patches of a newly completed expansion.
  //   Phase B (every 72f): Steady oversaturation / mined-out relocation (1 worker per 3s).
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (depots.size() < 2 || frame - rt.lastWorkerTransferFrame_ < 24) return;

  struct DepotSat
  {
    BWAPI::Unit depot;
    int liveMinerals;
    int workers;
    std::vector<BWAPI::Unit> minPatches;
  };
  std::vector<DepotSat> sats;
  sats.reserve(depots.size());
  auto donorFloor = [](int patches) {
    return std::min(16, std::max(10, patches + 4));
  };
  auto miningTile = [](BWAPI::Unit u) {
    const auto patch = u->isGatheringMinerals() ? u->getOrderTarget() : nullptr;
    return patch && patch->exists() && patch->getType().isMineralField()
               ? patch->getTilePosition()
               : u->getTilePosition();
  };
  for (size_t i = 0; i < depots.size(); ++i)
  {
    DepotSat ds;
    ds.depot = depots[i];
    ds.liveMinerals = 0;
    ds.workers = 0;
    const BWAPI::TilePosition dtp = depots[i]->getTilePosition();
    const int dElev = BWAPI::Broodwar->getGroundHeight(dtp.x + 1, dtp.y + 1) / 2;
    for (auto& m : minerals)
    {
      if (!m || !m->exists() || m->getResources() <= 0) continue;
      const BWAPI::TilePosition mt = m->getTilePosition();
      if (!mt.isValid()) continue;
      if ((BWAPI::Broodwar->getGroundHeight(mt.x, mt.y) / 2) != dElev) continue;
      if (tileDist(mt, dtp) <= 10.5)
      {
        ++ds.liveMinerals;
        ds.minPatches.push_back(m);
      }
    }
    sats.push_back(ds);
  }
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
    if (u->isGatheringGas() || u->isCarryingGas() || u->isConstructing() || u->isRepairing()) continue;
    if (isWorkerReserved(rt, u->getID())) continue;
    const BWAPI::TilePosition wt = miningTile(u);
    const int wElev = BWAPI::Broodwar->getGroundHeight(wt.x, wt.y) / 2;
    int bestIdx = -1;
    double bestDist = 14.0001;
    for (size_t i = 0; i < sats.size(); ++i)
    {
      const BWAPI::TilePosition dtp = sats[i].depot->getTilePosition();
      const int dElev = BWAPI::Broodwar->getGroundHeight(dtp.x + 1, dtp.y + 1) / 2;
      if (dElev != wElev) continue;
      const double d = tileDist(wt, dtp);
      if (d < bestDist) { bestDist = d; bestIdx = static_cast<int>(i); }
    }
    if (bestIdx >= 0) sats[static_cast<size_t>(bestIdx)].workers += 1;
  }

  int activeMinBases = 0;
  int totalMinWorkers = 0;
  for (size_t i = 0; i < sats.size(); ++i)
  {
    totalMinWorkers += sats[i].workers;
    if (sats[i].liveMinerals >= 4 && !sats[i].minPatches.empty()) ++activeMinBases;
  }
  const int fairShare = (activeMinBases >= 2)
                            ? std::max(6, (totalMinWorkers + activeMinBases - 1) / activeMinBases)
                            : 14;

  auto pickLeastCrystal = [&](const std::vector<BWAPI::Unit>& patches) -> BWAPI::Unit
  {
    BWAPI::Unit best = nullptr;
    int bestCnt = 0x7fffffff;
    for (size_t i = 0; i < patches.size(); ++i)
    {
      const int cnt = assignedCount[patches[i]->getID()];
      if (cnt < bestCnt) { bestCnt = cnt; best = patches[i]; }
    }
    return best;
  };

  // Phase A: Instant burst transfer to newly completed expansions.
  {
    int burstRecv = -1;
    int burstDonor = -1;
    for (size_t i = 0; i < sats.size(); ++i)
    {
      const int target = std::min(8, std::min(std::max(6, fairShare), sats[i].liveMinerals));
      if (sats[i].liveMinerals >= 4 && !sats[i].minPatches.empty() && sats[i].workers < target)
      {
        if (burstRecv < 0 || sats[i].workers < sats[static_cast<size_t>(burstRecv)].workers)
          burstRecv = static_cast<int>(i);
      }
      const int keepFloor = std::min(donorFloor(sats[i].liveMinerals), std::max(8, fairShare));
      if (sats[i].workers > keepFloor)
      {
        if (burstDonor < 0 || sats[i].workers > sats[static_cast<size_t>(burstDonor)].workers)
          burstDonor = static_cast<int>(i);
      }
    }
    if (burstRecv >= 0 && burstDonor >= 0 && burstRecv != burstDonor)
    {
      const DepotSat& rds = sats[static_cast<size_t>(burstRecv)];
      const DepotSat& dds = sats[static_cast<size_t>(burstDonor)];
      const int recvTarget = std::min(8, std::min(std::max(6, fairShare), rds.liveMinerals));
      const int donorKeep = std::min(donorFloor(dds.liveMinerals), std::max(8, fairShare));
      const int recvNeed = recvTarget - rds.workers;
      const int donorAvail = dds.workers - donorKeep;
      const int maxBurst = std::min(4, std::min(recvNeed, donorAvail));
      if (maxBurst > 0)
      {
        const BWAPI::TilePosition donorTp = dds.depot->getTilePosition();
        const int donorElev = BWAPI::Broodwar->getGroundHeight(donorTp.x + 1, donorTp.y + 1) / 2;
        BWAPI::Unit refMin = rds.minPatches[0];
        struct Cand { BWAPI::Unit w; int d; };
        std::vector<Cand> cands;
        for (auto& u : self->getUnits())
        {
          if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
          if (u->isConstructing() || u->isRepairing() || u->isGatheringGas() || u->isCarryingGas()) continue;
          if (u->isCarryingMinerals()) continue;
          if (isWorkerReserved(rt, u->getID())) continue;
          if (!(u->isIdle() || u->isGatheringMinerals())) continue;
          const BWAPI::TilePosition wt = miningTile(u);
          if ((BWAPI::Broodwar->getGroundHeight(wt.x, wt.y) / 2) != donorElev) continue;
          if (tileDist(wt, donorTp) > 14.0) continue;
          if (!u->hasPath(refMin)) continue;
          cands.push_back(Cand{ u, u->getDistance(refMin) });
        }
        std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.d < b.d; });
        int sent = 0;
        for (size_t i = 0; i < cands.size() && sent < maxBurst; ++i)
        {
          BWAPI::Unit pick = pickLeastCrystal(rds.minPatches);
          if (!pick) break;
          if (!rt.allowAction(ApmPriority::Standard)) break;
          if (cands[i].w->gather(pick))
          {
            rt.commitAction();
            assignedCount[pick->getID()] += 1;
            ++sent;
          }
        }
        if (sent > 0)
        {
          rt.lastWorkerTransferFrame_ = frame;
          rt.recordEvent("cmd: burst transfer " + std::to_string(sent) +
                         " pre-built workers -> expansion (" +
                         std::to_string(rds.depot->getTilePosition().x) + "," +
                         std::to_string(rds.depot->getTilePosition().y) + ")");
          return;
        }
      }
    }
  }

  // Phase B: Steady oversaturation / mined-out relocation (at most 1 worker per 3s).
  if (frame - rt.lastWorkerTransferFrame_ < 72) return;

  int donorIdx = -1;
  int recvIdx = -1;
  int maxIdx = -1;
  for (size_t i = 0; i < sats.size(); ++i)
  {
    if (maxIdx < 0 || sats[i].workers > sats[static_cast<size_t>(maxIdx)].workers)
      maxIdx = static_cast<int>(i);
    const int donorCap = std::min(std::max(10, fairShare + 2), sats[i].liveMinerals * 2 + 2);
    const bool isDonor = (sats[i].liveMinerals == 0)
                             ? (sats[i].workers > 0)
                             : (sats[i].workers > donorCap);
    if (isDonor)
    {
      if (donorIdx < 0 || sats[i].workers > sats[static_cast<size_t>(donorIdx)].workers)
        donorIdx = static_cast<int>(i);
    }
    const int want = std::min(std::max(6, fairShare), std::min(14, sats[i].liveMinerals * 2));
    if (sats[i].liveMinerals >= 4 && !sats[i].minPatches.empty() && sats[i].workers < want)
    {
      if (recvIdx < 0 || sats[i].workers < sats[static_cast<size_t>(recvIdx)].workers)
        recvIdx = static_cast<int>(i);
    }
  }
  if (donorIdx < 0 && maxIdx >= 0 && recvIdx >= 0 && maxIdx != recvIdx &&
      sats[static_cast<size_t>(maxIdx)].workers >= sats[static_cast<size_t>(recvIdx)].workers + 3 &&
      sats[static_cast<size_t>(maxIdx)].workers > std::max(6, fairShare))
  {
    donorIdx = maxIdx;
  }
  if (donorIdx < 0 || recvIdx < 0 || donorIdx == recvIdx) return;

  const BWAPI::TilePosition donorTp = sats[static_cast<size_t>(donorIdx)].depot->getTilePosition();
  const int donorElev = BWAPI::Broodwar->getGroundHeight(donorTp.x + 1, donorTp.y + 1) / 2;
  BWAPI::Unit recvMin = pickLeastCrystal(sats[static_cast<size_t>(recvIdx)].minPatches);
  if (!recvMin) return;
  BWAPI::Unit bestWorker = nullptr;
  int bestD = 0x7fffffff;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
    if (u->isConstructing() || u->isRepairing() || u->isGatheringGas() || u->isCarryingGas()) continue;
    if (u->isCarryingMinerals()) continue;
    if (isWorkerReserved(rt, u->getID())) continue;
    if (!(u->isIdle() || u->isGatheringMinerals())) continue;
    const BWAPI::TilePosition wt = miningTile(u);
    if ((BWAPI::Broodwar->getGroundHeight(wt.x, wt.y) / 2) != donorElev) continue;
    if (tileDist(wt, donorTp) > 14.0) continue;
    if (!u->hasPath(recvMin)) continue;
    const int d = u->getDistance(recvMin);
    if (d < bestD) { bestD = d; bestWorker = u; }
  }
  if (bestWorker && rt.allowAction(ApmPriority::Standard) && bestWorker->gather(recvMin))
  {
    rt.commitAction();
    rt.lastWorkerTransferFrame_ = frame;
    assignedCount[recvMin->getID()] += 1;
    rt.recordEvent("cmd: transfer worker#" + std::to_string(bestWorker->getID()) +
                   " to expansion (" + std::to_string(sats[static_cast<size_t>(recvIdx)].depot->getTilePosition().x) +
                   "," + std::to_string(sats[static_cast<size_t>(recvIdx)].depot->getTilePosition().y) + ")");
  }
}

bool tryExecute(Runtime& rt, const Demand& d, int reserveM, int reserveG)
{
  switch (d.kind)
  {
    case DemandKind::BuildStructure: return tryBuildStructure(rt, d);
    case DemandKind::TrainUnit:      return tryTrain(rt, d, reserveM, reserveG);
    case DemandKind::AssignGas:      return tryAssignGas(rt, d);
    case DemandKind::Research:       return tryResearch(rt, d);
    default:                         return true;
  }
}

bool tryTrain(Runtime& rt, const Demand& d, int reserveM, int reserveG)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  BWAPI::UnitType type = d.unit;
  if (!type.isValid() || type == BWAPI::UnitTypes::Unknown || type == BWAPI::UnitTypes::None) return false;

  // Delegate race-specific unit production (Zerg Larva/morphs, Protoss Archon merges).
  if (rt.raceStrategy().isSpecialTrainType(type))
    return rt.raceStrategy().tryTrainSpecial(rt, d, reserveM, reserveG);

  // Never block early worker production when economy is still tiny (< 8 workers).
  // Escrow cost of in-flight walking builders so arriving SCVs/Probes/Drones still have funds.
  int pendM = 0, pendG = 0;
  if (!(type.isWorker() && rt.bb().workers < 6))
    rt.pendingBuildCost(pendM, pendG);
  const bool applyReserve = !(type.isWorker() && rt.bb().workers < 8);
  const int effMinerals = self->minerals() - pendM - (applyReserve ? reserveM : 0);
  const int effGas = self->gas() - pendG - (applyReserve ? reserveG : 0);
  const int freeSupply = self->supplyTotal() - self->supplyUsed();
  // The train channel is shared by Gateways, Robotics Facilities and Stargates.
  // Only the executor sees the final research/build escrow. Use spare minerals
  // while gas accumulates, preserving room for the original order unless capped.
  if (rt.thuban_.active && type.gasPrice() > 0 && effMinerals >= 400 &&
      rt.bb().countDone(BWAPI::UnitTypes::Protoss_Gateway) >= 5)
  {
    const auto zealot = BWAPI::UnitTypes::Protoss_Zealot;
    const bool waitingForGas = effGas < type.gasPrice() &&
                               freeSupply >= type.supplyRequired() + zealot.supplyRequired();
    const bool lastSlot = self->supplyTotal() >= 400 && freeSupply < type.supplyRequired() &&
                          freeSupply >= zealot.supplyRequired();
    if (waitingForGas || lastSlot) type = zealot;
  }
  if (effMinerals < type.mineralPrice() || (type == d.unit && effGas < type.gasPrice())) return false;
  if (type.isWorker() && BWAPI::Broodwar->getFrameCount() - rt.lastWorkerTrainFrame_ < 12) return false;
  if (type.supplyRequired() > 0 && type.supplyRequired() > freeSupply) return false;
  if (!rt.prereqsMet(type)) return false;

  const BWAPI::UnitType producer = type.whatBuilds().first;
  if (!producer.isValid() || producer == BWAPI::UnitTypes::Unknown || producer == BWAPI::UnitTypes::None) return false;

  BWAPI::UnitType requiredAddon = BWAPI::UnitTypes::None;
  const std::map<BWAPI::UnitType, int>& reqs = type.requiredUnits();
  for (std::map<BWAPI::UnitType, int>::const_iterator it = reqs.begin(); it != reqs.end(); ++it)
  {
    if (it->first.isValid() && it->first.isAddon())
    {
      requiredAddon = it->first;
      break;
    }
  }

  BWAPI::Unit picked = nullptr;
  if (type.isWorker())
  {
    // Prefer the idle depot with the fewest nearby workers (skipping mined-out bases if another
    // idle depot still has live minerals) so newly finished 2nd/3rd bases saturate quickly.
    int bestWorkerScore = 0x7fffffff;
    const BWAPI::Unitset& mins = BWAPI::Broodwar->getMinerals();
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType() != producer || !u->isCompleted()) continue;
      if (u->isConstructing() || u->isTraining()) continue;
      const BWAPI::TilePosition dtp = u->getTilePosition();
      const int dElev = BWAPI::Broodwar->getGroundHeight(dtp.x + 1, dtp.y + 1) / 2;
      int nearMins = 0;
      for (auto& m : mins)
      {
        if (!m || !m->exists() || m->getResources() <= 0) continue;
        const BWAPI::TilePosition mt = m->getTilePosition();
        if (mt.isValid() && (BWAPI::Broodwar->getGroundHeight(mt.x, mt.y) / 2) == dElev &&
            tileDist(mt, dtp) <= 10.5)
          ++nearMins;
      }
      int nearWorkers = 0;
      for (auto& w : self->getUnits())
      {
        if (!w || !w->exists() || !w->getType().isWorker() || !w->isCompleted()) continue;
        const BWAPI::TilePosition wt = w->getTilePosition();
        if (wt.isValid() && (BWAPI::Broodwar->getGroundHeight(wt.x, wt.y) / 2) == dElev &&
            tileDist(wt, dtp) <= 14.0)
          ++nearWorkers;
      }
      const int score = (nearMins == 0 ? 1000 : 0) + nearWorkers;
      if (score < bestWorkerScore)
      {
        bestWorkerScore = score;
        picked = u;
      }
    }
  }
  else
  {
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType() != producer || !u->isCompleted()) continue;
      if (producer.requiresPsi() && !u->isPowered()) continue;
      if (u->isConstructing() || u->isTraining()) continue;
      BWAPI::Unit addon = u->getAddon();
      if (requiredAddon != BWAPI::UnitTypes::None)
      {
        if (!addon || !addon->exists() || !addon->isCompleted() || addon->getType() != requiredAddon)
          continue;
        picked = u;
        break;
      }
      // Prefer a bare producer first so addon-equipped Factories/Starports stay free for Tanks/Vessels.
      if (!addon && producer.canBuildAddon())
      {
        picked = u;
        break;
      }
      if (!picked) picked = u;
    }
  }
  if (picked)
  {
    if (!rt.allowAction(ApmPriority::Critical)) return false;
    if (picked->train(type))
    {
      rt.commitAction();
      if (type.isWorker()) rt.lastWorkerTrainFrame_ = BWAPI::Broodwar->getFrameCount();
      rt.recordEvent("cmd: train " + type.getName());
      return true;
    }
  }
  return false;
}

bool tryBuildStructure(Runtime& rt, const Demand& d)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  const BWAPI::UnitType type = d.unit;
  if (!type.isValid() || type == BWAPI::UnitTypes::Unknown || type == BWAPI::UnitTypes::None) return false;
  if (!type.isBuilding()) return false;
  const std::string tname = type.getName();
  const std::string place = (d.placement == BuildPlacement::Geyser) ? "geyser"
                          : (d.placement == BuildPlacement::Expansion) ? "expand" : "near";
  int pendM = 0, pendG = 0;
  rt.pendingBuildCost(pendM, pendG);
  const int reqBuildM = (d.placement == BuildPlacement::Expansion)
                            ? std::max(type.mineralPrice(), static_cast<int>(d.minMinerals + 0.5))
                            : type.mineralPrice();
  if (self->minerals() - pendM < reqBuildM || self->gas() - pendG < type.gasPrice()) return false;
  if (!rt.prereqsMet(type))
  {
    rt.logOnce("build:" + tname + ":prereq", "exec: cannot start " + tname + " (prerequisites not met)");
    return false;
  }

  // Delegate race-specific non-worker buildings (Terran addons, Zerg building morphs).
  if (rt.raceStrategy().isSpecialBuildType(type))
    return rt.raceStrategy().tryBuildSpecial(rt, d);

  BWAPI::TilePosition target = BWAPI::TilePositions::None;

  // Normally use the main. A grid extension should favor the least powered expansion.
  BWAPI::TilePosition mainBase = rt.bb().selfBase;
  int bestCoverage = -1;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isResourceDepot() || !u->isCompleted()) continue;
    const auto base = u->getTilePosition();
    if (d.label != "extendPsi")
    {
      mainBase = base;
      break;
    }
    int coverage = 0;
    for (auto& p : self->getUnits())
      if (p && p->exists() && p->getType() == BWAPI::UnitTypes::Protoss_Pylon &&
          tileDist(p->getTilePosition(), base) <= 16.0) ++coverage;
    if (bestCoverage < 0 || coverage < bestCoverage)
    {
      bestCoverage = coverage;
      mainBase = base;
    }
  }

  if (d.placement == BuildPlacement::Geyser)
  {
    target = d.base.isValid() && type == BWAPI::UnitTypes::Protoss_Assimilator
             ? protossDefense::geyserAt(rt, d.base) : findGeyserTileForBuild(rt, mainBase, type);
  }
  else if (protossDefense::isLocal(d))
  {
    if (!d.base.isValid()) return false;
    target = rt.raceStrategy().findBuildTile(rt, d.base, type);
  }
  else if (d.placement == BuildPlacement::Expansion)
  {
    const PlayerState& st = rt.bb();
    for (size_t i = 0; i < st.expansionSites.size(); ++i)
    {
      const BWAPI::TilePosition& cand = st.expansionSites[i].tile;
      if (!placementReady(rt, cand, type, false)) continue;
      target = cand;
      rt.logOnce("expand:site:" + std::to_string(target.x) + "," + std::to_string(target.y),
                 "exec: trying expansion site (" + std::to_string(target.x) + "," + std::to_string(target.y) + ")");
      break;
    }
  }
  else
  {
    if (!mainBase.isValid()) return false;
    target = rt.raceStrategy().findBuildTile(rt, mainBase, type);
    if (!target.isValid() && type != BWAPI::UnitTypes::Terran_Bunker &&
        type != BWAPI::UnitTypes::Terran_Missile_Turret)
    {
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isResourceDepot() || !u->isCompleted()) continue;
        const BWAPI::TilePosition dtp = u->getTilePosition();
        if (!dtp.isValid() || dtp == mainBase) continue;
        target = rt.raceStrategy().findBuildTile(rt, dtp, type);
        if (target.isValid()) break;
      }
    }
  }
  if (!target.isValid())
  {
    rt.logOnce("build:" + tname + ":" + place + ":notile", "exec: no valid build tile for " + tname + " (placement=" + place + ")");
    const int cd = (type == BWAPI::UnitTypes::Terran_Bunker ||
                    type == BWAPI::UnitTypes::Terran_Missile_Turret) ? 600 : 60;
    rt.blockBuildAttempt(d.label, BWAPI::TilePositions::None, BWAPI::Broodwar->getFrameCount(), cd);
    // A full power grid can stall production indefinitely even with spare supply.
    // Extend it one Pylon at a time, with a cap for genuinely unbuildable maps.
    const bool richGateway = rt.thuban_.active && type == BWAPI::UnitTypes::Protoss_Gateway &&
        rt.bb().countDone(type) >= 5 && self->minerals() - pendM >= 1500;
    if (!protossDefense::isLocal(d) && type.requiresPsi() && (rt.bb().supplyLeft < 32 || richGateway) &&
        !rt.isBuildLabelCoolingDown("extendPsi"))
    {
      const auto pylon = BWAPI::UnitTypes::Protoss_Pylon;
      const int completed = rt.countOwn(pylon, false);
      if (completed < (richGateway ? 30 : 25) && rt.countOwn(pylon, true) == completed)
      {
        Demand power;
        power.kind = DemandKind::BuildStructure;
        power.unit = pylon;
        power.label = "extendPsi";
        return tryBuildStructure(rt, power);
      }
    }
    return false;
  }

  // Anti-duplicate guard: never dispatch a second worker if any worker is already heading
  // to place this exact building type at this exact tile.
  {
    const BWAPI::Position targetCenter = tileToCenter(target, type.tileWidth(), type.tileHeight());
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->getType().isWorker()) continue;
      if (u->getOrder() != BWAPI::Orders::PlaceBuilding) continue;
      if (u->getBuildType() != type) continue;
      const BWAPI::Position otp = u->getOrderTargetPosition();
      if (otp.isValid() && otp.getDistance(targetCenter) <= 2.0 * 32.0) return false;
      if (u->getBuildUnit() && u->getBuildUnit()->exists() && u->getBuildUnit()->getTilePosition() == target)
        return false;
    }
  }

  // Pick a builder worker: strongly prefer empty-handed, non-gas workers so we neither stall
  // gas income nor throw away carried cargo.
  //   Tier 0 (0)      : idle & empty-handed
  //   Tier 1 (100000) : non-gas, empty-handed (+2000 if actively mining vs walking to patch)
  //   Tier 2 (300000) : non-gas, carrying minerals
  //   Tier 3 (500000) : gathering gas, empty-handed
  //   Tier 4 (700000) : carrying gas
  const BWAPI::Position targetPos(target);
  BWAPI::Unit worker = nullptr;
  int bestScore = 0x7fffffff;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    if (!u->getType().isWorker() || !u->isCompleted() || u->isConstructing() || u->isRepairing()) continue;
    if (isWorkerReserved(rt, u->getID())) continue;
    const bool carryingMin = u->isCarryingMinerals();
    const bool carryingGas = u->isCarryingGas();
    const bool gatheringGas = u->isGatheringGas();
    const bool available = u->isIdle() || u->isGatheringMinerals() || gatheringGas || carryingMin || carryingGas;
    if (!available) continue;

    int tierBase = 700000;
    if (carryingGas)
    {
      tierBase = 700000;
    }
    else if (gatheringGas)
    {
      tierBase = 500000;
    }
    else if (carryingMin)
    {
      tierBase = 300000;
    }
    else if (u->isIdle())
    {
      tierBase = 0;
    }
    else
    {
      tierBase = 100000 + (u->getOrder() == BWAPI::Orders::MiningMinerals ? 2000 : 0);
    }

    const int distance = u->getDistance(targetPos);
    const int score = tierBase + distance + (d.base.isValid() && distance > 14 * 32 ? 200000 : 0);
    if (score < bestScore)
    {
      bestScore = score;
      worker = u;
    }
  }
  if (!worker)
  {
    rt.logOnce("build:" + tname + ":noworker", "exec: no available worker to build " + tname);
    return false;
  }

  // Reveal the full expansion footprint before issuing build() to avoid Unbuildable_Location.
  // Stand ~4 tiles outside the footprint (toward main base) so the worker's 7-tile sight reveals
  // all 4x3 tiles without physically blocking the Command Center placement spot.
  if (d.placement == BuildPlacement::Expansion)
  {
    bool allExplored = true;
    for (int dy = 0; dy < type.tileHeight() && allExplored; ++dy)
    {
      for (int dx = 0; dx < type.tileWidth(); ++dx)
      {
        if (!BWAPI::Broodwar->isExplored(target.x + dx, target.y + dy))
        {
          allExplored = false;
          break;
        }
      }
    }
    if (!allExplored)
    {
      const int frame = BWAPI::Broodwar->getFrameCount();
      if (frame - rt.expandScoutFrame_ >= 360)
      {
        BWAPI::Position scoutPos = tileToCenter(target, type.tileWidth(), type.tileHeight());
        if (mainBase.isValid())
        {
          const BWAPI::Position center = scoutPos;
          const BWAPI::Position mainPos = baseCenter(mainBase);
          const double vx = static_cast<double>(mainPos.x - center.x);
          const double vy = static_cast<double>(mainPos.y - center.y);
          const double vl = std::sqrt(vx * vx + vy * vy);
          if (vl > 32.0)
          {
            const int mapPxW = BWAPI::Broodwar->mapWidth() * 32;
            const int mapPxH = BWAPI::Broodwar->mapHeight() * 32;
            const int sx = std::max(64, std::min(mapPxW - 64, center.x + static_cast<int>((vx / vl) * (4.0 * 32.0))));
            const int sy = std::max(64, std::min(mapPxH - 64, center.y + static_cast<int>((vy / vl) * (4.0 * 32.0))));
            const BWAPI::Position outside(sx, sy);
            if (outside.isValid()) scoutPos = outside;
          }
        }
        if (!rt.allowAction(ApmPriority::Standard)) return false;
        if (worker->move(scoutPos))
        {
          rt.commitAction();
          rt.expandScoutFrame_ = frame;
          rt.logOnce("expand:scout:" + std::to_string(target.x) + "," + std::to_string(target.y),
                     "exec: scouting unexplored expansion site (" + std::to_string(target.x) + "," + std::to_string(target.y) + ")");
          rt.recordEvent("cmd: scout expansion (" + std::to_string(target.x) + "," + std::to_string(target.y) +
                         ") by worker#" + std::to_string(worker->getID()));
        }
      }
      return true;
    }

    // Live claim check after the site is revealed: never build on an expansion already taken by
    // an ally (buildings / depot / >=2 mining workers) or another player's depot.
    bool claimed = false;
    int allyWorkersNear = 0;
    for (auto& u : BWAPI::Broodwar->getAllUnits())
    {
      if (!u || !u->exists()) continue;
      BWAPI::Player owner = u->getPlayer();
      if (!owner || owner == self) continue;
      const BWAPI::TilePosition utp = u->getTilePosition();
      if (!utp.isValid()) continue;
      const BWAPI::UnitType ut = u->getType();
      if (ut.isResourceDepot() && tileDist(utp, target) < 12.0) { claimed = true; break; }
      if (owner->isAlly(self))
      {
        if (ut.isBuilding() && tileDist(utp, target) < 12.0) { claimed = true; break; }
        if (ut.isWorker() && tileDist(utp, target) < 10.0) ++allyWorkersNear;
      }
    }
    if (claimed || allyWorkersNear >= 2)
    {
      const int frame = BWAPI::Broodwar->getFrameCount();
      rt.blockBuildAttempt(d.label, target, frame);
      rt.invalidateExpansionSites(frame);
      rt.logLine("exec: expansion site (" + std::to_string(target.x) + "," + std::to_string(target.y) +
                 ") already claimed by ally/other, skipping");
      return false;
    }
  }

  if (!rt.allowAction(ApmPriority::Critical)) return false;
  if (worker->build(type, target))
  {
    rt.commitAction();
    Runtime::PendingBuild pb;
    pb.type = type;
    pb.tile = target;
    pb.workerId = worker->getID();
    pb.startFrame = BWAPI::Broodwar->getFrameCount();
    pb.label = d.label;
    rt.pendingBuilds_.push_back(pb);
    if (d.placement == BuildPlacement::Expansion) rt.invalidateExpansionSites(BWAPI::Broodwar->getFrameCount());
    rt.recordEvent("cmd: build " + tname + " by worker#" + std::to_string(worker->getID()) +
                   " at (" + std::to_string(target.x) + "," + std::to_string(target.y) + ")");
    return true;
  }
  rt.logOnce("build:" + tname + ":" + place + ":buildfail",
          "exec: build command failed for " + tname + " at (" + std::to_string(target.x) + "," + std::to_string(target.y) +
          ") err=" + BWAPI::Broodwar->getLastError().c_str());
  rt.recordEvent("fail: build " + tname + " at (" + std::to_string(target.x) + "," + std::to_string(target.y) +
                 ") err=" + BWAPI::Broodwar->getLastError().c_str());
  rt.blockBuildAttempt(d.label, target, BWAPI::Broodwar->getFrameCount());
  if (d.placement == BuildPlacement::Expansion)
    rt.invalidateExpansionSites(BWAPI::Broodwar->getFrameCount());
  return false;
}

bool tryAssignGas(Runtime& rt, const Demand& d)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  const double perGas = d.a;
  if (perGas <= 0.0) return true;

  std::vector<BWAPI::Unit> refineries;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isRefinery() || !u->isCompleted()) continue;
    if (rt.bb().gas >= 200 && u->getResources() <= 0) continue;
    refineries.push_back(u);
  }
  if (refineries.empty()) return false;

  std::map<int, int> refCount;
  for (size_t i = 0; i < refineries.size(); ++i) refCount[refineries[i]->getID()] = 0;

  int assigned = 0;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isWorker()) continue;
    if (!(u->isGatheringGas() || u->isCarryingGas())) continue;
    ++assigned;
    BWAPI::Unit tgt = u->getOrderTarget();
    if (!tgt || !tgt->exists()) tgt = u->getTarget();
    if (tgt && tgt->exists() && tgt->getType().isRefinery())
    {
      refCount[tgt->getID()] += 1;
    }
    else
    {
      BWAPI::Unit closest = nullptr;
      int bd = 0x7fffffff;
      for (size_t i = 0; i < refineries.size(); ++i)
      {
        const int dd = u->getDistance(refineries[i]);
        if (dd < bd) { bd = dd; closest = refineries[i]; }
      }
      if (closest) refCount[closest->getID()] += 1;
    }
  }
  const int needed = rt.effectiveGasWorkerCap(static_cast<int>(refineries.size()), perGas);
  if (assigned >= needed || (rt.bb().mineralWorkers < 6 && rt.bb().gas >= 80)) return true;

  const int perRefMax = std::max(1, std::min(static_cast<int>(perGas + 0.5), 3));
  const BWAPI::Position mainPos = rt.bb().selfBase.isValid() ? baseCenter(rt.bb().selfBase) : BWAPI::Positions::None;
  BWAPI::Unit targetRef = nullptr;
  int bestRefCnt = perRefMax;
  double bestRefMainDist = 1e18;
  for (size_t i = 0; i < refineries.size(); ++i)
  {
    const int cnt = refCount[refineries[i]->getID()];
    if (cnt >= perRefMax) continue;
    const double dm = mainPos.isValid() ? refineries[i]->getPosition().getDistance(mainPos) : 0.0;
    if (!targetRef || cnt < bestRefCnt || (cnt == bestRefCnt && dm < bestRefMainDist))
    {
      bestRefCnt = cnt;
      bestRefMainDist = dm;
      targetRef = refineries[i];
    }
  }
  if (!targetRef) return true;

  BWAPI::Unit worker = nullptr;
  int bestDist = 0x7fffffff;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    if (!u->getType().isWorker() || !u->isCompleted() || u->isConstructing() || u->isRepairing()) continue;
    if (isWorkerReserved(rt, u->getID())) continue;
    if (u->isGatheringGas() || u->isCarryingGas()) continue;
    const bool available = u->isIdle() || u->isGatheringMinerals() || u->isCarryingMinerals();
    if (!available) continue;
    if (!u->hasPath(targetRef)) continue;
    const int dist = u->getDistance(targetRef);
    if (dist < bestDist)
    {
      bestDist = dist;
      worker = u;
    }
  }
  if (!worker) return false;
  if (!rt.allowAction(ApmPriority::Critical)) return false;
  if (worker->gather(targetRef))
  {
    rt.commitAction();
    rt.recordEvent("cmd: assign gas worker#" + std::to_string(worker->getID()) +
                   " -> ref#" + std::to_string(targetRef->getID()));
    return true;
  }
  return false;
}

bool tryResearch(Runtime& rt, const Demand& d)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;

  int pendM = 0, pendG = 0;
  rt.pendingBuildCost(pendM, pendG);

  if (d.tech != BWAPI::TechTypes::None && d.tech != BWAPI::TechTypes::Unknown)
  {
    if (self->hasResearched(d.tech) || self->isResearching(d.tech)) return true;
    if (self->minerals() - pendM < d.tech.mineralPrice() || self->gas() - pendG < d.tech.gasPrice()) return false;
    const BWAPI::UnitType producer = d.tech.whatResearches();
    if (!producer.isValid()) return false;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType() != producer || !u->isCompleted()) continue;
      if (!u->isIdle() || (producer.requiresPsi() && !u->isPowered())) continue;
      if (!rt.allowAction(ApmPriority::Critical)) return false;
      if (u->research(d.tech)) { rt.commitAction(); rt.recordEvent("cmd: research " + d.label); return true; }
      rt.recordEvent("fail: research " + d.label + " err=" + BWAPI::Broodwar->getLastError().c_str());
    }
    return false;
  }

  if (d.upgrade != BWAPI::UpgradeTypes::None && d.upgrade != BWAPI::UpgradeTypes::Unknown)
  {
    const int curLvl = self->getUpgradeLevel(d.upgrade);
    const int maxLvl = std::min(d.upgrade.maxRepeats(), self->getMaxUpgradeLevel(d.upgrade));
    if (maxLvl <= 0 || curLvl >= maxLvl || self->isUpgrading(d.upgrade)) return true;
    const int lvl = curLvl + 1;
    const BWAPI::UnitType req = d.upgrade.whatsRequired(lvl);
    if (req.isValid() && req != BWAPI::UnitTypes::None && req != BWAPI::UnitTypes::Unknown &&
        rt.countOwn(req, false) <= 0)
      return false;
    if (self->minerals() - pendM < d.upgrade.mineralPrice(lvl) || self->gas() - pendG < d.upgrade.gasPrice(lvl)) return false;
    const BWAPI::UnitType producer = d.upgrade.whatUpgrades();
    if (!producer.isValid()) return false;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType() != producer || !u->isCompleted()) continue;
      if (!u->isIdle() || (producer.requiresPsi() && !u->isPowered())) continue;
      if (!rt.allowAction(ApmPriority::Critical)) return false;
      if (u->upgrade(d.upgrade)) { rt.commitAction(); rt.recordEvent("cmd: research " + d.label); return true; }
      rt.recordEvent("fail: research " + d.label + " err=" + BWAPI::Broodwar->getLastError().c_str());
    }
    return false;
  }
  return true;
}

// Checks whether a combat unit should receive a fresh move or attack-move order.
// Never cancels an active attack frame, interrupts a unit already engaging an enemy in range,
// interrupts a Medic actively healing, moves a sieged Tank / burrowed Lurker, or re-spams
// AttackMove toward the same target area.
bool shouldIssueCombatMove(BWAPI::Player self, BWAPI::Unit u, const BWAPI::Position& target,
                           bool forceMove, bool turn, bool retry)
{
  if (!u || !u->exists() || !target.isValid()) return false;
  if (u->isLoaded()) return false;
  if (u->isSieged() || u->isBurrowed()) return false;
  const BWAPI::UnitType ut = u->getType();
  if (ut == BWAPI::UnitTypes::Terran_Science_Vessel || ut == BWAPI::UnitTypes::Protoss_Observer) return false;
  if (u->isAttackFrame() || u->isStartingAttack()) return false;

  const BWAPI::Order ord = u->getOrder();
  if (ord == BWAPI::Orders::MedicHeal || ord == BWAPI::Orders::CastPsionicStorm || ord == BWAPI::Orders::ArchonWarp ||
      ord == BWAPI::Orders::DarkArchonMeld || ord == BWAPI::Orders::CompletingArchonSummon) return false;

  // Let TerranStrategy own Vulture engagement kiting and mine deployment.
  if (ut == BWAPI::UnitTypes::Terran_Vulture)
  {
    if (ord == BWAPI::Orders::PlaceMine) return false;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isFlyer() || et.isBeacon() || et.isSpecialBuilding()) continue;
        if (u->getDistance(eu) <= 8 * 32) return false;
      }
    }
  }

  if (forceMove)
  {
    if (!turn && u->getDistance(target) <= 3 * 32) return false;
    const BWAPI::Position otp = u->getOrderTargetPosition();
    if (!retry && ord == BWAPI::Orders::Move && otp.isValid() &&
        otp.getDistance(target) <= (turn ? 8 : 3 * 32)) return false;
    return true;
  }

  if (u->isAttacking() || ord == BWAPI::Orders::AttackUnit)
  {
    BWAPI::Unit ot = u->getOrderTarget();
    if (ot && ot->exists() && ot->getPlayer() != self &&
        (u->isInWeaponRange(ot) || u->getDistance(ot) <= 10 * 32))
      return false;
  }

  if (ord == BWAPI::Orders::AttackMove || ord == BWAPI::Orders::HealMove)
  {
    const BWAPI::Position otp = u->getOrderTargetPosition();
    if (otp.isValid() && otp.getDistance(target) <= (turn ? 8 : 5 * 32)) return false;
  }

  if (!turn && u->isIdle() && u->getDistance(target) <= 2 * 32) return false;

  return true;
}

// Issues combat orders in human-like 12-unit BWAPI::Unitset control groups so a 36-unit army
// consumes 3 APM actions instead of 36.
void issueBatchedCombatMove(Runtime& rt, const std::vector<BWAPI::Unit>& units, const BWAPI::Position& target, bool forceMove)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self || !target.isValid() || units.empty()) return;

  struct Batch { BWAPI::Position goal; bool move; BWAPI::Unitset units; };
  std::vector<Batch> batches;
  std::vector<BWAPI::Position> turns;
  const int frame = BWAPI::Broodwar->getFrameCount();
  const bool protoss = self->getRace() == BWAPI::Races::Protoss;
  for (auto u : units)
  {
    if (!u || !u->exists() || u->isLoaded()) continue;
    const auto lock = rt.disengageUntil_.find(u->getID());
    if (lock != rt.disengageUntil_.end() && frame < lock->second) continue;
    auto goal = target;
    bool move = forceMove, retry = false;
    const bool groundNav = !u->isFlying() && !u->isSieged() && !u->isBurrowed() &&
                           !u->isAttackFrame() && !u->isStartingAttack() &&
                           !(u->getType() == BWAPI::UnitTypes::Terran_Vulture &&
                             u->getOrder() == BWAPI::Orders::PlaceMine);
    if (groundNav)
    {
      const auto order = u->getOrder();
      const auto enemy = u->getOrderTarget();
      const bool locked = (u->isAttacking() || order == BWAPI::Orders::AttackUnit) &&
                          enemy && enemy->exists() && enemy->getPlayer() != self;
      if (!forceMove && locked && u->isInWeaponRange(enemy)) continue;
      // Break an unreachable AttackUnit lock even when our route runs
      // parallel to the river, with the bridge still ahead.
      if (locked && !rt.groundRoute_.direct(u->getPosition(), enemy->getPosition())) move = true;
      if (!rt.groundRoute_.direct(u->getPosition(), target))
      {
        retry = rt.groundRoute_.stalled(u, frame);
        const auto previous = (order == BWAPI::Orders::AttackMove || order == BWAPI::Orders::Move)
                              ? u->getOrderTargetPosition() : BWAPI::Positions::None;
        goal = rt.groundRoute_.waypoint(u->getPosition(), target, turns, previous, retry);
        if (goal != target)
        {
          if (retry || (order == BWAPI::Orders::Move && previous == goal)) move = true;
          if (std::find(turns.begin(), turns.end(), goal) == turns.end()) turns.push_back(goal);
        }
      }
    }
    if (!shouldIssueCombatMove(self, u, goal, move, goal != target, retry)) continue;
    auto batch = std::find_if(batches.begin(), batches.end(), [&](const Batch& b) {
      return b.goal == goal && b.move == move && b.units.size() < 12;
    });
    if (batch == batches.end()) { batches.push_back({goal, move, {}}); batch = batches.end()-1; }
    batch->units.insert(u);
  }
  for (auto& batch : batches)
  {
    if (!rt.allowAction(ApmPriority::Standard)) break;
    const bool ok = batch.move ? batch.units.move(batch.goal) : batch.units.attack(batch.goal);
    if (!ok) continue;
    rt.commitAction();
    if (batch.goal != target && frame >= rt.nextDetourLogFrame_)
    {
      rt.recordEvent("squad: ground detour via (" + std::to_string(batch.goal.x / 32) + "," +
                     std::to_string(batch.goal.y / 32) + ") to (" + std::to_string(target.x / 32) +
                     "," + std::to_string(target.y / 32) + ")");
      rt.nextDetourLogFrame_ = frame + 240;
    }
  }
}

BWAPI::Position centerOfUnits(const std::vector<BWAPI::Unit>& units)
{
  if (units.empty()) return BWAPI::Positions::None;
  double sx = 0.0, sy = 0.0;
  for (size_t i = 0; i < units.size(); ++i)
  {
    const BWAPI::Position p = units[i]->getPosition();
    sx += static_cast<double>(p.x);
    sy += static_cast<double>(p.y);
  }
  return BWAPI::Position(static_cast<int>(sx / static_cast<double>(units.size())),
                         static_cast<int>(sy / static_cast<double>(units.size())));
}

double sumSupply(const std::vector<BWAPI::Unit>& units)
{
  double s = 0.0;
  for (size_t i = 0; i < units.size(); ++i)
    s += static_cast<double>(units[i]->getType().supplyRequired()) * 0.5;
  return s;
}

bool tileHasBuilding(const BWAPI::TilePosition& tp)
{
  const BWAPI::Unitset us = BWAPI::Broodwar->getUnitsOnTile(tp);
  for (auto& u : us)
  {
    if (u && u->exists() && u->getType().isBuilding()) return true;
  }
  return false;
}

// Picks the best reachable high-ground staging position near `center`, biased forward toward
// `towards` with an optional perpendicular flank offset (`flankSign * flankTiles`).
BWAPI::Position findBestHighGroundPos(const BWAPI::Position& center,
                                      const BWAPI::Position& towards,
                                      int minRadiusTiles,
                                      int maxRadiusTiles,
                                      int flankSign,
                                      int flankTiles)
{
  if (!center.isValid()) return BWAPI::Positions::None;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const int cx = center.x / 32;
  const int cy = center.y / 32;

  BWAPI::Position desired = center;
  if (towards.isValid())
  {
    const double vx = static_cast<double>(towards.x - center.x);
    const double vy = static_cast<double>(towards.y - center.y);
    const double vl = std::sqrt(vx * vx + vy * vy);
    if (vl > 32.0)
    {
      const double ux = vx / vl;
      const double uy = vy / vl;
      const double px = -uy * static_cast<double>(flankSign * flankTiles * 32);
      const double py = ux * static_cast<double>(flankSign * flankTiles * 32);
      const double fwd = static_cast<double>(std::max(0, maxRadiusTiles / 2) * 32);
      const int dx = std::max(64, std::min(mw * 32 - 64, center.x + static_cast<int>(ux * fwd + px)));
      const int dy = std::max(64, std::min(mh * 32 - 64, center.y + static_cast<int>(uy * fwd + py)));
      desired = BWAPI::Position(dx, dy);
    }
  }

  BWAPI::Position bestPos = BWAPI::Positions::None;
  double bestScore = -1e18;
  const int minR2 = minRadiusTiles * minRadiusTiles;
  const int maxR2 = maxRadiusTiles * maxRadiusTiles;

  for (int oy = -maxRadiusTiles; oy <= maxRadiusTiles; oy += 2)
  {
    for (int ox = -maxRadiusTiles; ox <= maxRadiusTiles; ox += 2)
    {
      const int r2 = ox * ox + oy * oy;
      if (r2 < minR2 || r2 > maxR2) continue;
      const int tx = cx + ox;
      const int ty = cy + oy;
      if (tx < 2 || ty < 2 || tx >= mw - 2 || ty >= mh - 2) continue;
      if (!isTileFullyWalkable(tx, ty, mw, mh)) continue;
      const BWAPI::TilePosition tp(tx, ty);
      if (tileHasBuilding(tp)) continue;
      const BWAPI::Position pos(tx * 32 + 16, ty * 32 + 16);
      if (!pos.isValid() || !BWAPI::Broodwar->hasPath(center, pos)) continue;

      const int elev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
      double score = static_cast<double>(elev) * 35.0;
      score -= pos.getDistance(desired) * 0.12;
      if (score > bestScore)
      {
        bestScore = score;
        bestPos = pos;
      }
    }
  }
  return bestPos;
}

// Computes and caches the defensive guard anchor for idle / newly trained reserve units:
//   - With 2+ bases: forward high-ground edge outside the farthest expansion (natural).
//   - With 1 base: high-ground ramp/choke point 8..16 ground tiles from main toward enemy.
BWAPI::Position computeHomeGuardPos(Runtime& rt)
{
  const PlayerState& b = rt.bb();
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (rt.homeGuardPos_.isValid() &&
      rt.homeGuardDepotCount_ == b.ownDepotPos.size() &&
      frame - rt.homeGuardCacheFrame_ < 240)
  {
    return rt.homeGuardPos_;
  }

  rt.homeGuardCacheFrame_ = frame;
  rt.homeGuardDepotCount_ = b.ownDepotPos.size();
  const BWAPI::Position mainPos = baseCenter(b.selfBase);
  const BWAPI::Position enemyPos = baseCenter(b.enemyBase);
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();

  // Unified battlefield-BFS guard anchor: works identically for normal ramps, inverted ramps,
  // bridges/chokes, and open expansions without ever rallying to a safe back-door peninsula.
  const BWAPI::TilePosition outGoal = b.enemyBase.isValid()
                                          ? b.enemyBase
                                          : BWAPI::TilePosition(mw / 2, mh / 2);
  BWAPI::TilePosition frontDepotTile = b.selfBase;
  BaseExitInfo frontExit;
  if (b.ownDepotPos.size() >= 2 && b.selfBase.isValid())
  {
    BWAPI::Player self = BWAPI::Broodwar->self();
    if (self && self->getRace() == BWAPI::Races::Protoss)
    {
      const auto natural = protossDefense::natural(rt);
      if (natural.isValid()) frontDepotTile = natural;
    }
    else if (self)
    {
      const BaseExitInfo mainExit = analyzeBaseExit(b.selfBase, outGoal);
      int bestBfDist = 0x7fffffff;
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isResourceDepot()) continue;
        const BWAPI::TilePosition utp = u->getTilePosition();
        if (!utp.isValid() || tileDist(utp, b.selfBase) <= 8.0) continue;
        const BaseExitInfo expExit = analyzeBaseExit(utp, outGoal);
        if (!expExit.valid || !expExit.leadsToBattlefield) continue;
        if (mainExit.leadsToBattlefield && expExit.battlefieldDist >= mainExit.battlefieldDist - 4)
          continue;
        if (expExit.battlefieldDist < bestBfDist)
        {
          bestBfDist = expExit.battlefieldDist;
          frontDepotTile = utp;
          frontExit = expExit;
        }
      }
      if (!frontExit.valid && mainExit.valid) frontExit = mainExit;
    }
  }

  if (frontDepotTile.isValid())
  {
    const BWAPI::Position frontDepotPos = baseCenter(frontDepotTile);
    const BaseExitInfo exitInfo = frontExit.valid ? frontExit : analyzeBaseExit(frontDepotTile, outGoal);
    if (exitInfo.valid && exitInfo.guardTile.isValid())
    {
      BWAPI::Position bestPos = BWAPI::Positions::None;
      double bestScore = -1e18;
      for (int oy = -4; oy <= 4; ++oy)
      {
        for (int ox = -4; ox <= 4; ++ox)
        {
          const int tx = exitInfo.guardTile.x + ox;
          const int ty = exitInfo.guardTile.y + oy;
          if (tx < 2 || ty < 2 || tx >= mw - 2 || ty >= mh - 2) continue;
          if (!isTileFullyWalkable(tx, ty, mw, mh)) continue;
          if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != exitInfo.depotElev) continue;
          const BWAPI::TilePosition tp(tx, ty);
          if (tileHasBuilding(tp)) continue;
          if (tileDist(tp, frontDepotTile) <= 4.0) continue;

          bool nearMineral = false;
          for (size_t i = 0; i < b.mineralSpots.size(); ++i)
          {
            if (tileDist(b.mineralSpots[i].tile, tp) <= 5.0) { nearMineral = true; break; }
          }
          if (nearMineral) continue;

          const BWAPI::Position pos(tx * 32 + 16, ty * 32 + 16);
          if (!pos.isValid() || !BWAPI::Broodwar->hasPath(frontDepotPos, pos)) continue;

          int openNeighbors = 0;
          for (int ny = -1; ny <= 1; ++ny)
          {
            for (int nx = -1; nx <= 1; ++nx)
            {
              if (isTileFullyWalkable(tx + nx, ty + ny, mw, mh)) ++openNeighbors;
            }
          }
          if (openNeighbors < 6) continue;

          const double score = -tileDist(tp, exitInfo.guardTile) * 4.0 +
                               static_cast<double>(openNeighbors) * 2.5;
          if (score > bestScore)
          {
            bestScore = score;
            bestPos = pos;
          }
        }
      }
      if (bestPos.isValid())
      {
        rt.homeGuardPos_ = bestPos;
        return rt.homeGuardPos_;
      }
    }
  }

  // Fallback for boxed-in spawns: 7 tiles away from main mineral cluster.
  if (b.selfBase.isValid())
  {
    double mx = 0.0, my = 0.0;
    int mc = 0;
    for (size_t i = 0; i < b.mineralSpots.size(); ++i)
    {
      if (tileDist(b.mineralSpots[i].tile, b.selfBase) <= 12.0)
      {
        mx += b.mineralSpots[i].pos.x;
        my += b.mineralSpots[i].pos.y;
        ++mc;
      }
    }
    if (mc > 0)
    {
      mx /= mc;
      my /= mc;
      const double vx = mainPos.x - mx;
      const double vy = mainPos.y - my;
      const double vl = std::sqrt(vx * vx + vy * vy);
      if (vl > 16.0)
      {
        const int sx = std::max(64, std::min(mw * 32 - 64, static_cast<int>(mainPos.x + (vx / vl) * (7.0 * 32.0))));
        const int sy = std::max(64, std::min(mh * 32 - 64, static_cast<int>(mainPos.y + (vy / vl) * (7.0 * 32.0))));
        const BWAPI::Position stage(sx, sy);
        if (stage.isValid() && BWAPI::Broodwar->hasPath(mainPos, stage))
        {
          rt.homeGuardPos_ = stage;
          return rt.homeGuardPos_;
        }
      }
    }
  }

  rt.homeGuardPos_ = mainPos;
  return rt.homeGuardPos_;
}

void issueArmyOrder(Runtime& rt, const Order& o)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  PlayerState& b = rt.bb();
  const std::string& kind = o.kind;
  if (kind.empty() || kind == "none") return;

  const int frame = BWAPI::Broodwar->getFrameCount();
  const bool protoss = self->getRace() == BWAPI::Races::Protoss;
  double templarSupply = 0;
  std::vector<BWAPI::Unit> army;
  army.reserve(b.combatUnits.size());
  for (size_t i = 0; i < b.combatUnits.size(); ++i)
  {
    BWAPI::Unit u = b.combatUnits[i];
    if (!u || !u->exists() || u->isLoaded()) continue;
    if (rt.thuban_.active && u->getType() == BWAPI::UnitTypes::Protoss_High_Templar)
    {
      templarSupply += u->getType().supplyRequired() * 0.5;
      continue;
    }
    if (b.enemyHasZerg && u->getType() == BWAPI::UnitTypes::Terran_Wraith) continue;
    if (u->getType() == BWAPI::UnitTypes::Terran_Vulture &&
        rt.mapControlVultureIds_.find(u->getID()) != rt.mapControlVultureIds_.end())
      continue;
    army.push_back(u);
  }

  BWAPI::Position target = BWAPI::Positions::None;
  if (o.target == "selfBase") target = baseCenter(b.selfBase);
  else if (o.target == "allyBase") target = baseCenter(b.allyBase);
  else if (o.target == "enemyBase" || o.target == "nearestEnemyBase") target = baseCenter(b.enemyBase);
  else if (o.target == "player") target = b.allyPosValid ? b.allyPos : baseCenter(b.allyBase);

  if (!target.isValid())
  {
    if (kind == "defend" || kind == "retreat") target = baseCenter(b.selfBase);
    else if (kind == "assist" || kind == "follow") target = b.allyPosValid ? b.allyPos : baseCenter(b.allyBase);
    else target = baseCenter(b.enemyBase);
  }
  if (protoss && b.frame < b.homeAlertUntil && b.homeAlertPos.isValid()) target = b.homeAlertPos;
  if (!target.isValid()) return;

  if (kind == "scout")
  {
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType().isWorker() && u->isCompleted() && !u->isConstructing() && u->isIdle() &&
          !isWorkerReserved(rt, u->getID()))
      {
        if (!rt.allowAction(ApmPriority::Standard)) break;
        if (u->move(target)) rt.commitAction();
        break;
      }
    }
    return;
  }

  if (army.empty() || !b.armyCenterValid)
  {
    rt.strikeSquadIds_.clear();
    rt.strikePhase_ = StrikePhase::Idle;
    rt.lastStrikeSupply_ = 0.0;
    rt.lastReserveSupply_ = 0.0;
    return;
  }

  const BWAPI::Position guardPos = computeHomeGuardPos(rt);
  double stationed = 0;
  if (protoss)
  {
    if ((kind == "defend" && o.target == "selfBase") || b.frame < b.homeAlertUntil)
    {
      const double relief = protossGround::sendRelief(rt, army);
      rt.strikeSquadIds_.clear();
      rt.strikePhase_ = StrikePhase::Idle;
      rt.lastStrikeSupply_ = 0;
      rt.lastReserveSupply_ = sumSupply(army) + relief;
      protossGround::defend(rt, army, guardPos);
      return;
    }
    if (kind == "attack" || kind == "assist" || kind == "defend" || kind == "follow")
      stationed = protossGround::stationGuards(rt, army, guardPos);
    stationed += protossGround::sendRelief(rt, army);
  }

  // Partition living completed combat units into forward strike squad vs home/expansion reserve.
  std::set<int> aliveIds;
  std::vector<BWAPI::Unit> strikeUnits;
  std::vector<BWAPI::Unit> reserveUnits;
  strikeUnits.reserve(army.size());
  reserveUnits.reserve(army.size());
  for (size_t i = 0; i < army.size(); ++i)
  {
    const int id = army[i]->getID();
    aliveIds.insert(id);
    if (rt.strikeSquadIds_.find(id) != rt.strikeSquadIds_.end())
      strikeUnits.push_back(army[i]);
    else
      reserveUnits.push_back(army[i]);
  }
  for (std::set<int>::iterator it = rt.strikeSquadIds_.begin(); it != rt.strikeSquadIds_.end(); )
  {
    if (aliveIds.find(*it) == aliveIds.end()) it = rt.strikeSquadIds_.erase(it);
    else ++it;
  }

  auto localEnemyCombatSupply = [&](const BWAPI::Position& center, double radiusPx) -> double
  {
    if (!center.isValid()) return 0.0;
    double sup = 0.0;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isWorker() || et.isBuilding() || et.isBeacon() || et.isSpecialBuilding()) continue;
        if (et.supplyRequired() <= 0) continue;
        const int distance = eu->getDistance(center);
        if (distance > radiusPx || (protoss && eu->isStasised())) continue;
        if (!eu->isFlying() && et.groundWeapon() != BWAPI::WeaponTypes::None &&
            distance > e->weaponMaxRange(et.groundWeapon()) + 32 &&
            !rt.groundRoute_.direct(center, eu->getPosition())) continue;
        sup += static_cast<double>(et.supplyRequired()) * 0.5;
      }
    }
    return sup;
  };

  auto localAllyCombatSupply = [&](const BWAPI::Position& center, double radiusPx) -> double
  {
    if (!center.isValid()) return 0.0;
    double sup = 0.0;
    for (BWAPI::Player p : BWAPI::Broodwar->allies())
    {
      if (!p || p->isDefeated() || p->isObserver()) continue;
      for (auto& au : p->getUnits())
      {
        if (!au || !au->exists() || !au->isCompleted()) continue;
        const BWAPI::UnitType at = au->getType();
        if (at.isWorker() || at.isBuilding() || at.isBeacon() || at.isSpecialBuilding()) continue;
        if (at.supplyRequired() <= 0) continue;
        if (au->getDistance(center) <= radiusPx)
          sup += static_cast<double>(at.supplyRequired()) * 0.5;
      }
    }
    return sup;
  };

  auto findNearestFriendlyDefenseAnchor = [&](const BWAPI::Position& from, const BWAPI::Position& fallback) -> BWAPI::Position
  {
    if (!from.isValid()) return fallback;
    const BWAPI::Position mainP = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;
    const double fromMainD = mainP.isValid() ? from.getDistance(mainP) : 1e18;
    BWAPI::Position best = BWAPI::Positions::None;
    double bestScore = 1e18;
    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists() || !f->isCompleted()) continue;
      const BWAPI::UnitType ft = f->getType();
      const bool isBunker = (ft == BWAPI::UnitTypes::Terran_Bunker && !f->getLoadedUnits().empty());
      const bool isSieged = (ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode);
      const bool isCannon = ft == BWAPI::UnitTypes::Protoss_Photon_Cannon && f->isPowered();
      if (!isBunker && !isSieged && !isCannon) continue;
      const double df = f->getDistance(from);
      if (df > 26.0 * 32.0) continue;
      if (mainP.isValid() && f->getPosition().getDistance(mainP) >= fromMainD) continue;
      const double sc = df - (isBunker ? 160.0 : 0.0);
      if (sc < bestScore) { bestScore = sc; best = f->getPosition(); }
    }
    return best.isValid() ? best : fallback;
  };

  if (kind == "attack")
  {
    double strikeSupply = sumSupply(strikeUnits);
    double reserveSupply = sumSupply(reserveUnits);
    BWAPI::Position strikeCenter = centerOfUnits(strikeUnits);

    // 1) Initial wave launch once a cohesive field force is ready.
    //    Account for Marines garrisoned in Bunkers and autonomous map-control/air wings so
    //    field reserveSupply never deadlocks behind o.minArmySupply.
    // Thuban's rear-line Templars count towards armySupply but follow the
    // wave independently. Still require at least 14 supply in the vanguard.
    const double launchThreshold = std::max(14.0, o.minArmySupply - (protoss ? stationed + templarSupply : 8.0));
    if (strikeUnits.empty() && reserveSupply + 1e-6 >= launchThreshold)
    {
      std::set<int> keepHomeIds;
      if (!protoss && b.ownDepotPos.size() >= 2 && reserveSupply >= 22.0 && guardPos.isValid())
      {
        int mannedGuardBunkers = 0;
        for (auto& f : self->getUnits())
        {
          if (!f || !f->exists() || !f->isCompleted()) continue;
          if (f->getType() == BWAPI::UnitTypes::Terran_Bunker &&
              !f->getLoadedUnits().empty() &&
              f->getDistance(guardPos) <= 16 * 32)
            ++mannedGuardBunkers;
        }
        const double keepCap = (mannedGuardBunkers >= 1) ? 2.5 : 5.0;
        double keptSupply = 0.0;
        // Prefer retaining 1 Siege Tank plus closest Marines/Vultures as mobile natural guard.
        std::vector<BWAPI::Unit> candidates = reserveUnits;
        std::sort(candidates.begin(), candidates.end(), [&](BWAPI::Unit a, BWAPI::Unit c)
        {
          const int aRank = (a->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) ? 2
                          : (a->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode) ? 1 : 0;
          const int cRank = (c->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) ? 2
                          : (c->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode) ? 1 : 0;
          if (aRank != cRank) return aRank > cRank;
          return a->getDistance(guardPos) < c->getDistance(guardPos);
        });
        for (size_t i = 0; i < candidates.size() && keptSupply < keepCap; ++i)
        {
          const double us = static_cast<double>(candidates[i]->getType().supplyRequired()) * 0.5;
          if (keptSupply + us <= keepCap + 0.5)
          {
            keepHomeIds.insert(candidates[i]->getID());
            keptSupply += us;
          }
        }
      }

      std::vector<BWAPI::Unit> newReserve;
      for (size_t i = 0; i < reserveUnits.size(); ++i)
      {
        if (keepHomeIds.find(reserveUnits[i]->getID()) != keepHomeIds.end())
        {
          newReserve.push_back(reserveUnits[i]);
        }
        else
        {
          rt.strikeSquadIds_.insert(reserveUnits[i]->getID());
          strikeUnits.push_back(reserveUnits[i]);
        }
      }
      reserveUnits.swap(newReserve);
      strikeSupply = sumSupply(strikeUnits);
      reserveSupply = sumSupply(reserveUnits);
      strikeCenter = centerOfUnits(strikeUnits);
      rt.strikeFlankSign_ = -rt.strikeFlankSign_;
      rt.strikePhase_ = StrikePhase::Advance;
      rt.strikeRegroupUntilFrame_ = 0;
      rt.strikeNextRegroupFrame_ = frame + 120;
      rt.elasticRetreatUntilFrame_ = 0;
      rt.recordEvent("squad: launch wave (" + std::to_string(static_cast<int>(strikeSupply + 0.5)) +
                     " supply, guard=" + std::to_string(static_cast<int>(stationed + reserveSupply + 0.5)) + ")");
    }

    // 2) Anti-trickle wave reinforcement: hold new units at natural/choke until a full wave forms
    //    (unless the strike group is still right beside the guard point).
    if (!strikeUnits.empty() && !reserveUnits.empty())
    {
      const double strikeDistFromGuard = strikeCenter.getDistance(guardPos);
      const double waveThreshold = (b.supplyUsed >= 175.0) ? 8.0 : 12.0;
      if (strikeDistFromGuard <= 16.0 * 32.0 || reserveSupply + 1e-6 >= waveThreshold)
      {
        int keepTankId = -1;
        if (b.ownDepotPos.size() >= 2 && strikeDistFromGuard > 16.0 * 32.0 && guardPos.isValid())
        {
          int bestRank = 0;
          int bestDist = 0x7fffffff;
          for (size_t i = 0; i < reserveUnits.size(); ++i)
          {
            BWAPI::Unit ru = reserveUnits[i];
            const BWAPI::UnitType rtType = ru->getType();
            const int rank = (rtType == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) ? 2
                           : (rtType == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode) ? 1 : 0;
            if (rank == 0) continue;
            const int d = ru->getDistance(guardPos);
            if (d > 10 * 32) continue;
            if (rank > bestRank || (rank == bestRank && d < bestDist))
            {
              bestRank = rank;
              bestDist = d;
              keepTankId = ru->getID();
            }
          }
          if (keepTankId >= 0 && (reserveSupply - 2.0) < std::max(6.0, waveThreshold - 2.0))
            keepTankId = -1;
        }

        double added = 0.0;
        std::vector<BWAPI::Unit> keptReserve;
        for (size_t i = 0; i < reserveUnits.size(); ++i)
        {
          BWAPI::Unit ru = reserveUnits[i];
          if (ru->getID() == keepTankId)
          {
            keptReserve.push_back(ru);
            continue;
          }
          rt.strikeSquadIds_.insert(ru->getID());
          strikeUnits.push_back(ru);
          added += static_cast<double>(ru->getType().supplyRequired()) * 0.5;
        }
        reserveUnits.swap(keptReserve);
        strikeSupply += added;
        reserveSupply = std::max(0.0, reserveSupply - added);
        strikeCenter = centerOfUnits(strikeUnits);
        if (strikeDistFromGuard > 16.0 * 32.0)
        {
          rt.recordEvent("squad: reinforce wave (+" + std::to_string(static_cast<int>(added + 0.5)) +
                         " supply -> total " + std::to_string(static_cast<int>(strikeSupply + 0.5)) +
                         (keepTankId >= 0 ? ", kept guard tank)" : ")"));
        }
      }
    }

    // 3) Pull thinned-out strike survivors back to the guard point instead of feeding them piecemeal.
    if (!strikeUnits.empty() && strikeSupply < 5.0 && strikeCenter.getDistance(guardPos) > 22.0 * 32.0)
    {
      rt.strikeSquadIds_.clear();
      rt.strikePhase_ = StrikePhase::Idle;
      for (size_t i = 0; i < strikeUnits.size(); ++i) reserveUnits.push_back(strikeUnits[i]);
      strikeUnits.clear();
      reserveSupply += strikeSupply;
      strikeSupply = 0.0;
      rt.recordEvent("squad: strike force depleted (<5 supply), regrouping at guard point");
    }

    // 4) Order reserveUnits to guard the expansion / choke point (or intercept nearby threats).
    if (!reserveUnits.empty())
    {
      BWAPI::Position homeThreat = BWAPI::Positions::None;
      double bestTd = 1e18;
      for (size_t i = 0; i < b.visibleEnemyPos.size(); ++i)
      {
        const BWAPI::Position& ep = b.visibleEnemyPos[i];
        bool nearHome = (ep.getDistance(guardPos) <= 22.0 * 32.0);
        if (!nearHome)
        {
          for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
          {
            if (ep.getDistance(b.ownDepotPos[k]) <= 22.0 * 32.0) { nearHome = true; break; }
          }
        }
        if (!nearHome) continue;
        const double d = ep.getDistance(guardPos);
        if (d < bestTd) { bestTd = d; homeThreat = ep; }
      }
      if (homeThreat.isValid())
      {
        issueBatchedCombatMove(rt, reserveUnits, homeThreat, false);
      }
      else if (guardPos.isValid())
      {
        std::vector<BWAPI::Unit> staging;
        staging.reserve(reserveUnits.size());
        for (size_t i = 0; i < reserveUnits.size(); ++i)
        {
          if (reserveUnits[i]->getDistance(guardPos) > 5.0 * 32.0)
            staging.push_back(reserveUnits[i]);
        }
        issueBatchedCombatMove(rt, staging, guardPos, false);
      }
    }

    // 5) Order forward strikeUnits with high-ground cohesion staging & flank waypoints.
    if (!strikeUnits.empty() && strikeCenter.isValid())
    {
      BWAPI::Position attackTarget = target;
      const auto nearEnemy = protoss ? protossGround::contact(rt, strikeCenter) :
                                      nearestVisibleEnemyPos(b, strikeCenter);
      if (nearEnemy.isValid() && nearEnemy.getDistance(strikeCenter) <= 18.0 * 32.0)
      {
        attackTarget = nearEnemy;
        rt.attackSweepValid_ = false;
        rt.attackSearching_ = false;
      }
      else
      {
        const BWAPI::Position baseT = target;
        if (!rt.attackSearching_ && strikeCenter.getDistance(baseT) <= 8.0 * 32.0 &&
            rt.groundRoute_.direct(strikeCenter, baseT))
          rt.attackSearching_ = true;

        if (rt.attackSearching_)
        {
          if (rt.attackSweepValid_ && rt.attackSweep_.isValid() &&
              strikeCenter.getDistance(rt.attackSweep_) <= 4.0 * 32.0 &&
              rt.groundRoute_.direct(strikeCenter, rt.attackSweep_))
          {
            rt.attackVisited_.push_back(rt.attackSweep_);
            rt.attackSweepValid_ = false;
          }
          if (!rt.attackSweepValid_ || !rt.attackSweep_.isValid())
          {
            BWAPI::Position sweep = BWAPI::Positions::None;
            double bestD = 1e18;
            for (size_t i = 0; i < b.allStartLocations.size(); ++i)
            {
              const BWAPI::TilePosition& tp = b.allStartLocations[i];
              if (!tp.isValid()) continue;
              if (tileDist(tp, b.selfBase) < 12.0) continue;
              if (b.allyExists && b.allyBase.isValid() && tileDist(tp, b.allyBase) < 12.0) continue;
              const BWAPI::Position c = baseCenter(tp);
              if (c.getDistance(baseT) < 10.0 * 32.0) continue;
              if (isVisitedPos(rt, c)) continue;
              const double d = strikeCenter.getDistance(c);
              if (d < bestD) { bestD = d; sweep = c; }
            }
            if (!sweep.isValid())
            {
              for (size_t i = 0; i < b.mineralSpots.size(); ++i)
              {
                const PlayerState::MineralSpot& ms = b.mineralSpots[i];
                if (!ms.tile.isValid()) continue;
                if (tileDist(ms.tile, b.selfBase) < 14.0) continue;
                if (b.allyExists && b.allyBase.isValid() && tileDist(ms.tile, b.allyBase) < 14.0) continue;
                const BWAPI::Position& mp = ms.pos;
                if (mp.getDistance(baseT) < 12.0 * 32.0) continue;
                if (isVisitedPos(rt, mp)) continue;
                const double d = strikeCenter.getDistance(mp);
                if (d < bestD) { bestD = d; sweep = mp; }
              }
            }
            if (sweep.isValid())
            {
              rt.attackSweep_ = sweep;
              rt.attackSweepValid_ = true;
              const std::string key = "attack:sweep:" + std::to_string(sweep.x) + "," + std::to_string(sweep.y);
              rt.logOnce(key, "exec: nothing at attack target, sweeping to (" + std::to_string(sweep.x) + "," +
                                  std::to_string(sweep.y) + ")");
            }
            else
            {
              rt.attackVisited_.clear();
            }
          }
          if (rt.attackSweepValid_ && rt.attackSweep_.isValid()) attackTarget = rt.attackSweep_;
        }
      }

      // Elastic fighting retreat when visibly outnumbered forward of our fortified line.
      const double localEnemy = localEnemyCombatSupply(strikeCenter, 18.0 * 32.0);
      const double localAlly = localAllyCombatSupply(strikeCenter, 18.0 * 32.0);
      double localFriend = localAlly;
      for (auto unit : strikeUnits)
        if (!protoss || unit->getDistance(strikeCenter) <= 18 * 32)
          localFriend += unit->getType().supplyRequired() * 0.5;
      const bool outnumbered = (localEnemy >= 8.0 && localEnemy > localFriend * 1.35);
      if (outnumbered)
      {
        const BWAPI::Position fallback =
            findNearestFriendlyDefenseAnchor(strikeCenter, guardPos.isValid() ? guardPos : baseCenter(b.selfBase));
        BWAPI::Position retreatStep = fallback;
        if (fallback.isValid() && rt.groundRoute_.direct(strikeCenter, fallback))
        {
          const double vx = static_cast<double>(fallback.x - strikeCenter.x);
          const double vy = static_cast<double>(fallback.y - strikeCenter.y);
          const double vl = std::sqrt(vx * vx + vy * vy);
          if (vl > 10.0 * 32.0)
          {
            const int mw = BWAPI::Broodwar->mapWidth() * 32;
            const int mh = BWAPI::Broodwar->mapHeight() * 32;
            const int rx = std::max(64, std::min(mw - 64, strikeCenter.x + static_cast<int>((vx / vl) * (10.0 * 32.0))));
            const int ry = std::max(64, std::min(mh - 64, strikeCenter.y + static_cast<int>((vy / vl) * (10.0 * 32.0))));
            const BWAPI::Position stepPos(rx, ry);
            const BWAPI::Position hg = findBestHighGroundPos(stepPos, fallback, 0, 5, 0, 0);
            retreatStep = hg.isValid() ? hg : stepPos;
          }
        }
        const bool entering = (rt.strikePhase_ != StrikePhase::Retreat);
        rt.strikePhase_ = StrikePhase::Retreat;
        rt.elasticRetreatPos_ = retreatStep;
        rt.elasticRetreatUntilFrame_ = frame + 72;
        if (entering)
        {
          rt.recordEvent("squad: outnumbered (" + std::to_string(static_cast<int>(localFriend + 0.5)) +
                         " vs " + std::to_string(static_cast<int>(localEnemy + 0.5)) +
                         "), elastic fighting retreat");
        }
      }

      if (rt.strikePhase_ == StrikePhase::Retreat)
      {
        if (guardPos.isValid() && strikeCenter.getDistance(guardPos) <= 13.0 * 32.0)
        {
          rt.strikeSquadIds_.clear();
          rt.strikePhase_ = StrikePhase::Idle;
          rt.elasticRetreatUntilFrame_ = 0;
          rt.lastStrikeSupply_ = 0.0;
          rt.lastReserveSupply_ = strikeSupply + reserveSupply + stationed;
          rt.recordEvent("squad: merged back into fortified line");
          return;
        }
        if (frame >= rt.elasticRetreatUntilFrame_ &&
            (localEnemy < localFriend * 1.10 || localEnemy < 6.0))
        {
          rt.strikePhase_ = StrikePhase::Advance;
        }
        else if (rt.elasticRetreatPos_.isValid())
        {
          issueBatchedCombatMove(rt, strikeUnits, rt.elasticRetreatPos_, true);
          rt.lastStrikeSupply_ = strikeSupply;
          rt.lastReserveSupply_ = reserveSupply + stationed;
          return;
        }
      }

      // A column crossing a bridge can have its centre in the river. Never
      // call the vanguard back to that centre or project a waypoint through
      // water. Each bank follows the same objective from its own position.
      if (std::any_of(strikeUnits.begin(), strikeUnits.end(), [&](BWAPI::Unit u) {
            return !u->isFlying() && !u->isSieged() && !rt.groundRoute_.direct(u->getPosition(), attackTarget);
          }))
      {
        rt.strikePhase_ = StrikePhase::Advance;
        rt.strikeNextRegroupFrame_ = frame + 120;
        issueBatchedCombatMove(rt, strikeUnits, attackTarget, false);
        rt.lastStrikeSupply_ = strikeSupply;
        rt.lastReserveSupply_ = reserveSupply + stationed;
        return;
      }

      // Compute strike cohesion metrics.
      int inCluster = 0;
      double maxDist = 0.0;
      for (size_t i = 0; i < strikeUnits.size(); ++i)
      {
        const double d = strikeUnits[i]->getDistance(strikeCenter);
        if (d <= 10.0 * 32.0) ++inCluster;
        if (d > maxDist) maxDist = d;
      }
      const double inClusterRatio = static_cast<double>(inCluster) / static_cast<double>(strikeUnits.size());
      const double distToTarget = strikeCenter.getDistance(attackTarget);
      const bool enemyClose = nearEnemy.isValid() && nearEnemy.getDistance(strikeCenter) <= 13.0 * 32.0;

      if (enemyClose)
      {
        rt.strikePhase_ = StrikePhase::Assault;
      }
      else if (rt.strikePhase_ == StrikePhase::Rally)
      {
        if (inClusterRatio >= 0.75 || frame >= rt.strikeRegroupUntilFrame_)
          rt.strikePhase_ = (distToTarget <= 22.0 * 32.0) ? StrikePhase::Assault : StrikePhase::Advance;
      }
      else if (rt.strikePhase_ == StrikePhase::Advance)
      {
        const bool awayFromGuard = !guardPos.isValid() || strikeCenter.getDistance(guardPos) > 18.0 * 32.0;
        if (awayFromGuard && distToTarget <= 22.0 * 32.0 && distToTarget >= 12.0 * 32.0 &&
            inClusterRatio < 0.78 && frame >= rt.strikeNextRegroupFrame_)
        {
          const BWAPI::Position candRally = findBestHighGroundPos(strikeCenter, attackTarget, 0, 7, rt.strikeFlankSign_, 5);
          if (candRally.isValid() && rt.groundRoute_.direct(strikeCenter, candRally))
          {
            rt.strikeRallyPos_ = candRally;
            rt.strikePhase_ = StrikePhase::Rally;
            rt.strikeRegroupUntilFrame_ = frame + 120;
            rt.strikeNextRegroupFrame_ = frame + 300;
            rt.recordEvent("squad: staging on high ground before assault");
          }
        }
        else if (awayFromGuard && distToTarget > 22.0 * 32.0 && inClusterRatio < 0.65 &&
                 maxDist > 13.0 * 32.0 && frame >= rt.strikeNextRegroupFrame_)
        {
          const BWAPI::Position candRally = findBestHighGroundPos(strikeCenter, attackTarget, 0, 6, rt.strikeFlankSign_, 4);
          if (candRally.isValid() && rt.groundRoute_.direct(strikeCenter, candRally))
          {
            rt.strikeRallyPos_ = candRally;
            rt.strikePhase_ = StrikePhase::Rally;
            rt.strikeRegroupUntilFrame_ = frame + 144;
            rt.strikeNextRegroupFrame_ = frame + 360;
            rt.recordEvent("squad: regrouping stretched army on high ground");
          }
        }
        else if (distToTarget < 13.0 * 32.0)
        {
          rt.strikePhase_ = StrikePhase::Assault;
        }
      }
      else if (rt.strikePhase_ == StrikePhase::Assault)
      {
        if (distToTarget > 26.0 * 32.0 && !enemyClose)
          rt.strikePhase_ = StrikePhase::Advance;
      }

      if (rt.strikePhase_ == StrikePhase::Rally && rt.strikeRallyPos_.isValid())
      {
        std::vector<BWAPI::Unit> toRally;
        toRally.reserve(strikeUnits.size());
        for (size_t i = 0; i < strikeUnits.size(); ++i)
        {
          if (strikeUnits[i]->getDistance(rt.strikeRallyPos_) > 4.5 * 32.0)
            toRally.push_back(strikeUnits[i]);
        }
        issueBatchedCombatMove(rt, toRally, rt.strikeRallyPos_, false);
      }
      else if (rt.strikePhase_ == StrikePhase::Advance && distToTarget > 20.0 * 32.0)
      {
        const double vx = static_cast<double>(attackTarget.x - strikeCenter.x);
        const double vy = static_cast<double>(attackTarget.y - strikeCenter.y);
        const double vl = std::sqrt(vx * vx + vy * vy);
        BWAPI::Position waypoint = attackTarget;
        if (vl > 32.0)
        {
          const int mw = BWAPI::Broodwar->mapWidth() * 32;
          const int mh = BWAPI::Broodwar->mapHeight() * 32;
          const int wx = std::max(64, std::min(mw - 64, strikeCenter.x + static_cast<int>((vx / vl) * (14.0 * 32.0))));
          const int wy = std::max(64, std::min(mh - 64, strikeCenter.y + static_cast<int>((vy / vl) * (14.0 * 32.0))));
          const BWAPI::Position stepCenter(wx, wy);
          const BWAPI::Position hg = findBestHighGroundPos(stepCenter, attackTarget, 0, 5, rt.strikeFlankSign_, 4);
          if (hg.isValid() && rt.groundRoute_.direct(strikeCenter, hg) &&
              rt.groundRoute_.direct(hg, attackTarget)) waypoint = hg;
        }
        issueBatchedCombatMove(rt, strikeUnits, waypoint, false);
      }
      else
      {
        issueBatchedCombatMove(rt, strikeUnits, attackTarget, false);
      }
    }

    rt.lastStrikeSupply_ = strikeSupply;
    rt.lastReserveSupply_ = reserveSupply + stationed;
    return;
  }

  const BWAPI::Position armyCenter = b.armyCenter;

  // Splits `army` into a mandatory home choke/base rearguard and an expedition force so
  // rescuing/assisting allies never leaves our own bases/chokes unguarded against backstabs.
  auto splitHomeRearguard = [&](std::vector<BWAPI::Unit>& outGuard, std::vector<BWAPI::Unit>& outExpedition)
  {
    outGuard.clear();
    outExpedition.clear();
    if (!guardPos.isValid() || b.ownDepotPos.empty())
    {
      outExpedition = army;
      return;
    }

    const double armySup = sumSupply(army);
    int mannedGuardBunkers = 0;
    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists() || !f->isCompleted()) continue;
      if (f->getType() == BWAPI::UnitTypes::Terran_Bunker &&
          !f->getLoadedUnits().empty() &&
          f->getDistance(guardPos) <= 16 * 32)
        ++mannedGuardBunkers;
    }

    double rearguardCap = 4.0;
    if (armySup > 10.0)
    {
      rearguardCap = (mannedGuardBunkers >= 2)
                         ? std::max(4.0, std::min(8.0, armySup * 0.20))
                         : std::max(6.0, std::min(14.0, armySup * 0.28));
    }
    if (armySup >= 12.0)
      rearguardCap = std::min(rearguardCap, armySup * 0.50);

    std::vector<BWAPI::Unit> ranked = army;
    std::sort(ranked.begin(), ranked.end(), [&](BWAPI::Unit a, BWAPI::Unit c)
    {
      auto rankOf = [&](BWAPI::Unit u) -> int
      {
        const BWAPI::UnitType ut = u->getType();
        if (ut == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode && u->getDistance(guardPos) <= 14 * 32)
          return 3;
        if (ut == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
            ut == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode)
          return 2;
        return 1;
      };
      const int ra = rankOf(a);
      const int rc = rankOf(c);
      if (ra != rc) return ra > rc;
      return a->getDistance(guardPos) < c->getDistance(guardPos);
    });

    double kept = 0.0;
    for (size_t i = 0; i < ranked.size(); ++i)
    {
      const double us = static_cast<double>(ranked[i]->getType().supplyRequired()) * 0.5;
      if (kept + us <= rearguardCap + 0.5 && (armySup < 12.0 || kept < armySup * 0.5))
      {
        outGuard.push_back(ranked[i]);
        kept += us;
      }
      else
      {
        outExpedition.push_back(ranked[i]);
      }
    }

    if (!outGuard.empty())
    {
      BWAPI::Position homeThreat = BWAPI::Positions::None;
      double bestTd = 1e18;
      for (size_t i = 0; i < b.visibleEnemyPos.size(); ++i)
      {
        const BWAPI::Position& ep = b.visibleEnemyPos[i];
        bool nearHome = (ep.getDistance(guardPos) <= 22.0 * 32.0);
        if (!nearHome)
        {
          for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
          {
            if (ep.getDistance(b.ownDepotPos[k]) <= 22.0 * 32.0) { nearHome = true; break; }
          }
        }
        if (!nearHome) continue;
        const double d = ep.getDistance(guardPos);
        if (d < bestTd) { bestTd = d; homeThreat = ep; }
      }
      if (homeThreat.isValid())
      {
        issueBatchedCombatMove(rt, outGuard, homeThreat, false);
      }
      else
      {
        std::vector<BWAPI::Unit> staging;
        staging.reserve(outGuard.size());
        for (size_t i = 0; i < outGuard.size(); ++i)
        {
          if (outGuard[i]->getDistance(guardPos) > 5.0 * 32.0)
            staging.push_back(outGuard[i]);
        }
        issueBatchedCombatMove(rt, staging, guardPos, false);
      }
    }
  };

  if (kind == "assist")
  {
    const BWAPI::Position enemyPos = nearestVisibleEnemyPos(b, target);
    if (enemyPos.isValid() && enemyPos.getDistance(target) <= 16.0 * 32.0) target = enemyPos;
    std::vector<BWAPI::Unit> homeGuard;
    std::vector<BWAPI::Unit> expedition;
    splitHomeRearguard(homeGuard, expedition);
    rt.strikeSquadIds_.clear();
    for (size_t i = 0; i < expedition.size(); ++i) rt.strikeSquadIds_.insert(expedition[i]->getID());
    rt.lastStrikeSupply_ = sumSupply(expedition);
    rt.lastReserveSupply_ = sumSupply(homeGuard) + stationed;
    issueBatchedCombatMove(rt, expedition, target, false);
    return;
  }

  if (kind == "defend" && o.target == "allyBase")
  {
    const BWAPI::Position allyMain = baseCenter(b.allyBase);
    const BWAPI::Position refPos = b.lastDamagedAllyPosValid ? b.lastDamagedAllyPos : allyMain;
    BWAPI::Position threatPos = BWAPI::Positions::None;
    double bestThreatDist = 1e18;
    for (size_t i = 0; i < b.visibleEnemyPos.size(); ++i)
    {
      const BWAPI::Position& ep = b.visibleEnemyPos[i];
      bool nearAlly = false;
      for (size_t k = 0; k < b.allyDepotPos.size(); ++k)
      {
        if (ep.getDistance(b.allyDepotPos[k]) <= 32.0 * 32.0) { nearAlly = true; break; }
      }
      if (!nearAlly && b.lastDamagedAllyPosValid && (b.seconds - b.lastDamagedAlly) <= 15.0 &&
          ep.getDistance(b.lastDamagedAllyPos) <= 22.0 * 32.0)
      {
        nearAlly = true;
      }
      if (!nearAlly && allyMain.isValid() && ep.getDistance(allyMain) <= 32.0 * 32.0)
        nearAlly = true;
      if (!nearAlly) continue;
      const double d = refPos.isValid() ? ep.getDistance(refPos) : ep.getDistance(armyCenter);
      if (d < bestThreatDist) { bestThreatDist = d; threatPos = ep; }
    }

    BWAPI::Position rescueTarget = allyMain;
    if (threatPos.isValid())
    {
      rt.allyRescuePos_ = threatPos;
      rt.allyRescueUntilFrame_ = frame + 432;
      rescueTarget = threatPos;
    }
    else if (b.lastDamagedAllyPosValid && (b.seconds - b.lastDamagedAlly) <= 12.0)
    {
      rt.allyRescuePos_ = b.lastDamagedAllyPos;
      rt.allyRescueUntilFrame_ = std::max(rt.allyRescueUntilFrame_, frame + 432);
      rescueTarget = b.lastDamagedAllyPos;
    }
    else if (rt.allyRescuePos_.isValid() && frame < rt.allyRescueUntilFrame_)
    {
      rescueTarget = rt.allyRescuePos_;
    }

    const double strikeSupply = sumSupply(strikeUnits);
    const BWAPI::Position strikeCenter = centerOfUnits(strikeUnits);
    const double allyLocalEnemy = rescueTarget.isValid() ? localEnemyCombatSupply(rescueTarget, 22.0 * 32.0) : 0.0;
    const BWAPI::Position enemyMain = b.enemyBase.isValid() ? baseCenter(b.enemyBase) : BWAPI::Positions::None;
    const bool strikeDeepAtEnemy = !strikeUnits.empty() && strikeSupply >= 20.0 &&
                                   strikeCenter.isValid() && enemyMain.isValid() &&
                                   strikeCenter.getDistance(enemyMain) <= 36.0 * 32.0;
    const bool trivialRemotePoke = !strikeUnits.empty() && strikeSupply >= 20.0 &&
                                   strikeCenter.isValid() && rescueTarget.isValid() &&
                                   strikeCenter.getDistance(rescueTarget) > 75.0 * 32.0 &&
                                   allyLocalEnemy < 10.0;
    if (strikeDeepAtEnemy || trivialRemotePoke)
    {
      rt.lastStrikeSupply_ = strikeSupply;
      rt.lastReserveSupply_ = sumSupply(reserveUnits) + stationed;
      if (enemyMain.isValid())
        issueBatchedCombatMove(rt, strikeUnits, enemyMain, false);
      if (!reserveUnits.empty() && guardPos.isValid())
        issueBatchedCombatMove(rt, reserveUnits, guardPos, false);
      return;
    }

    std::vector<BWAPI::Unit> homeGuard;
    std::vector<BWAPI::Unit> expedition;
    splitHomeRearguard(homeGuard, expedition);
    rt.strikeSquadIds_.clear();
    for (size_t i = 0; i < expedition.size(); ++i) rt.strikeSquadIds_.insert(expedition[i]->getID());

    const BWAPI::Position expCenter = centerOfUnits(expedition);
    if (rt.allyRescuePos_.isValid() && expCenter.isValid() &&
        expCenter.getDistance(rt.allyRescuePos_) <= 10.0 * 32.0 &&
        !threatPos.isValid() && (b.seconds - b.lastDamagedAlly) > 4.0)
    {
      rt.allyRescueUntilFrame_ = 0;
      rt.allyRescuePos_ = BWAPI::Positions::None;
      rt.recordEvent("squad: ally rescue area cleared");
    }

    rt.lastStrikeSupply_ = sumSupply(expedition);
    rt.lastReserveSupply_ = sumSupply(homeGuard) + stationed;
    if (rescueTarget.isValid() && !expedition.empty())
      issueBatchedCombatMove(rt, expedition, rescueTarget, false);
    return;
  }

  if (kind == "defend")
  {
    BWAPI::Position threatPos = BWAPI::Positions::None;
    int bestThreatDist = 0x7fffffff;

    for (size_t i = 0; i < b.visibleEnemyPos.size(); ++i)
    {
      const BWAPI::Position& ep = b.visibleEnemyPos[i];
      bool nearProtected = false;
      if (o.target == "selfBase")
      {
        if (!b.ownDepotPos.empty())
        {
          for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
          {
            if (ep.getDistance(b.ownDepotPos[k]) <= 32.0 * 32.0) { nearProtected = true; break; }
          }
        }
        else if (ep.getDistance(target) <= 32.0 * 32.0)
        {
          nearProtected = true;
        }
        if (!nearProtected && b.lastDamagedSelfPosValid && (b.seconds - b.lastDamagedSelf) <= 8.0 &&
            ep.getDistance(b.lastDamagedSelfPos) <= 20.0 * 32.0)
        {
          nearProtected = true;
        }
      }
      else if (ep.getDistance(target) <= 32.0 * 32.0)
      {
        nearProtected = true;
      }
      if (!nearProtected) continue;
      const int d = static_cast<int>(ep.getDistance(armyCenter));
      if (d < bestThreatDist)
      {
        bestThreatDist = d;
        threatPos = ep;
      }
    }

    if (threatPos.isValid())
    {
      rt.defendAnchor_ = threatPos;
      rt.defendAnchorUntilFrame_ = frame + 120;
      target = threatPos;
    }
    else if (o.target == "selfBase" && b.lastDamagedSelfPosValid && (b.seconds - b.lastDamagedSelf) <= 6.0)
    {
      rt.defendAnchor_ = b.lastDamagedSelfPos;
      rt.defendAnchorUntilFrame_ = frame + 120;
      target = b.lastDamagedSelfPos;
    }
    else if (rt.defendAnchor_.isValid() && frame < rt.defendAnchorUntilFrame_)
    {
      if (armyCenter.getDistance(rt.defendAnchor_) <= 4.0 * 32.0)
        rt.defendAnchorUntilFrame_ = 0;
      else
        target = rt.defendAnchor_;
    }

    const bool activeDefense = threatPos.isValid() ||
                               (rt.defendAnchor_.isValid() && frame < rt.defendAnchorUntilFrame_);
    if (!activeDefense && o.target == "selfBase" && b.selfBase.isValid())
    {
      rt.strikeSquadIds_.clear();
      rt.strikePhase_ = StrikePhase::Idle;
      rt.lastStrikeSupply_ = 0.0;
      rt.lastReserveSupply_ = b.armySupply;
      const BWAPI::Position stagePos = guardPos.isValid() ? guardPos : target;
      std::vector<BWAPI::Unit> staging;
      staging.reserve(army.size());
      for (size_t i = 0; i < army.size(); ++i)
      {
        if (army[i]->getDistance(stagePos) > 5.0 * 32.0)
          staging.push_back(army[i]);
      }
      issueBatchedCombatMove(rt, staging, stagePos, false);
      return;
    }

    // If home/expansion is raided while a strong reserve force (or manned Bunker line) is already
    // present, let reserve clear the raid locally instead of dragging a forward strike force back.
    if (activeDefense && o.target == "selfBase" && !strikeUnits.empty())
    {
      const double strikeSupply = sumSupply(strikeUnits);
      const double reserveSupply = sumSupply(reserveUnits);
      const BWAPI::Position strikeCenter = centerOfUnits(strikeUnits);
      const double localRaidEnemy = localEnemyCombatSupply(target, 18.0 * 32.0);
      double localBunkerPower = 0.0;
      for (auto& f : self->getUnits())
      {
        if (f && f->exists() && f->isCompleted() &&
            f->getType() == BWAPI::UnitTypes::Terran_Bunker &&
            f->getDistance(target) <= 18.0 * 32.0)
          localBunkerPower += 2.0 * static_cast<double>(f->getLoadedUnits().size());
      }
      const double localHomeDef = reserveSupply + localBunkerPower;
      if (strikeSupply >= 12.0 &&
          strikeCenter.isValid() && b.selfBase.isValid() &&
          strikeCenter.getDistance(baseCenter(b.selfBase)) > 20.0 * 32.0 &&
          (localRaidEnemy <= 6.0 || localHomeDef >= localRaidEnemy * 1.15))
      {
        rt.lastStrikeSupply_ = strikeSupply;
        rt.lastReserveSupply_ = reserveSupply + stationed;
        if (!reserveUnits.empty())
          issueBatchedCombatMove(rt, reserveUnits, target, false);
        if (b.enemyBase.isValid())
          issueBatchedCombatMove(rt, strikeUnits, baseCenter(b.enemyBase), false);
        return;
      }
    }

    // Home elastic defense: if heavily outnumbered at an exposed expansion, fall back behind
    // the nearest Bunker/Mine line (or up the Main high-ground ramp) instead of feeding piecemeal.
    if (activeDefense && o.target == "selfBase")
    {
      const double localEnemy = localEnemyCombatSupply(target, 16.0 * 32.0);
      double bunkerBonus = 0.0;
      BWAPI::Position nearBunker = BWAPI::Positions::None;
      double bestBunkerScore = 1e18;
      const BWAPI::Position mainP = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;
      for (auto& f : self->getUnits())
      {
        if (!f || !f->exists() || !f->isCompleted() || f->getType() != BWAPI::UnitTypes::Terran_Bunker)
          continue;
        const double dt = f->getDistance(target);
        if (dt <= 16.0 * 32.0)
          bunkerBonus += 2.0 * static_cast<double>(f->getLoadedUnits().size());
        if (dt <= 18.0 * 32.0 && !f->getLoadedUnits().empty())
        {
          const double sc = dt + (mainP.isValid() ? f->getPosition().getDistance(mainP) * 0.25 : 0.0);
          if (sc < bestBunkerScore) { bestBunkerScore = sc; nearBunker = f->getPosition(); }
        }
      }
      const double localFriend = sumSupply(army) + localAllyCombatSupply(target, 16.0 * 32.0) + bunkerBonus;
      if (localEnemy >= 10.0 && localEnemy > localFriend * 1.40)
      {
        BWAPI::Position elasticPos = BWAPI::Positions::None;
        if (nearBunker.isValid() && mainP.isValid())
        {
          double vx = static_cast<double>(mainP.x - nearBunker.x);
          double vy = static_cast<double>(mainP.y - nearBunker.y);
          const double vl = std::sqrt(vx * vx + vy * vy);
          if (vl > 1.0)
          {
            const int mw = BWAPI::Broodwar->mapWidth() * 32;
            const int mh = BWAPI::Broodwar->mapHeight() * 32;
            elasticPos = BWAPI::Position(
                std::max(64, std::min(mw - 64, nearBunker.x + static_cast<int>((vx / vl) * (3.0 * 32.0)))),
                std::max(64, std::min(mh - 64, nearBunker.y + static_cast<int>((vy / vl) * (3.0 * 32.0)))));
          }
        }
        else if (localEnemy > localFriend * 1.85 && mainP.isValid())
        {
          elasticPos = mainP;
        }
        if (elasticPos.isValid())
        {
          rt.elasticRetreatUntilFrame_ = frame + 48;
          rt.elasticRetreatPos_ = elasticPos;
          const double threatDistFromElastic = target.getDistance(elasticPos);
          std::vector<BWAPI::Unit> pullBack;
          std::vector<BWAPI::Unit> holdFire;
          for (size_t i = 0; i < army.size(); ++i)
          {
            const double ud = army[i]->getDistance(elasticPos);
            const double ut = army[i]->getDistance(target);
            if (ud > 5.0 * 32.0 && ut < threatDistFromElastic)
              pullBack.push_back(army[i]);
            else
              holdFire.push_back(army[i]);
          }
          rt.strikeSquadIds_.clear();
          rt.strikePhase_ = StrikePhase::Retreat;
          rt.lastStrikeSupply_ = 0.0;
          rt.lastReserveSupply_ = b.armySupply;
          if (!pullBack.empty()) issueBatchedCombatMove(rt, pullBack, elasticPos, true);
          if (!holdFire.empty()) issueBatchedCombatMove(rt, holdFire, elasticPos, false);
          return;
        }
      }
    }

    rt.strikeSquadIds_.clear();
    rt.strikePhase_ = StrikePhase::Idle;
    rt.lastStrikeSupply_ = 0.0;
    rt.lastReserveSupply_ = b.armySupply;
    issueBatchedCombatMove(rt, army, target, false);
    return;
  }

  if (!target.isValid()) return;
  const bool forceMove = (kind == "follow");
  rt.lastStrikeSupply_ = protoss ? sumSupply(army) : b.armySupply;
  rt.lastReserveSupply_ = stationed;
  issueBatchedCombatMove(rt, army, target, forceMove);
}

}  // namespace scai
