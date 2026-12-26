#pragma once

#include <BWAPI.h>

#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "IRaceStrategy.h"
#include "BwaiNames.h"
#include "Json.h"
#include "GroundRoute.h"

namespace scai
{
class Executor;

// Development weights (0..100) read from plan.profile.
struct Profile
{
  enum { DimCount = 7 };
  double w[DimCount];

  Profile();
  double get(const std::string& id) const;
};

// Persistent military intent written by the decision tree.
struct Order
{
  std::string kind;
  std::string target;
  double minArmySupply;
  double issuedAt;

  Order() : kind("none"), minArmySupply(0.0), issuedAt(0.0) {}
};

enum class DemandKind { None, BuildStructure, TrainUnit, AssignGas, Research };
enum class BuildPlacement { NearBase, Geyser, Expansion };
enum class StrikePhase { Idle = 0, Rally = 1, Advance = 2, Assault = 3, Retreat = 4 };

// Priority tiers for APM throttling so macro, supply, and spells are never starved by micro.
enum class ApmPriority { Critical = 0, Standard = 1, Micro = 2 };

// Hybrid sliding-window + token-bucket APM limiter.
// Modes: "normal" (default 300 APM), "pro" (default 550 APM), "berserk" (unlimited, cap_ == 0).
class ApmLimiter
{
public:
  ApmLimiter();

  void reset(int frame = 0);
  void setMode(const std::string& mode, int cap, int frame);
  void update(int frame);
  bool allow(int frame, ApmPriority prio);
  void commit(int frame);

  int currentApm(int frame);
  int droppedWindow(int frame);
  int droppedTotal() const { return droppedTotal_; }
  const std::string& mode() const { return mode_; }
  int cap() const { return cap_; }
  bool isUnlimited() const { return cap_ <= 0; }

private:
  double maxBurst() const;

  std::string mode_;
  int cap_;
  std::deque<int> actionFrames_;
  std::deque<int> droppedFrames_;
  double tokens_;
  int lastRefillFrame_;
  int droppedTotal_;
};

// A production demand produced by a production-tree leaf and executed by Executor.
struct Demand
{
  DemandKind kind;
  BWAPI::UnitType unit;
  BWAPI::TechType tech;
  BWAPI::UpgradeType upgrade;
  BuildPlacement placement;
  BWAPI::TilePosition base = BWAPI::TilePositions::None;
  double a;             // extra numeric argument (workers per refinery for AssignGas)
  double minMinerals;   // used for expand
  std::string label;

  Demand()
    : kind(DemandKind::None), unit(BWAPI::UnitTypes::None), tech(BWAPI::TechTypes::None),
      upgrade(BWAPI::UpgradeTypes::None), placement(BuildPlacement::NearBase), a(0.0), minMinerals(0.0)
  {
  }
};

// Independent execution channels: each channel carries its own in-flight demand and retry
// timer, so a slow demand in one channel (e.g. training marines continuously) never blocks
// demands of another channel (e.g. constructing the next building with another SCV).
enum DemandChannel
{
  ChTrain = 0,     // TrainUnit
  ChBuild = 1,     // BuildStructure (near base / geyser)
  ChExpand = 2,    // BuildStructure (expansion)
  ChResearch = 3,  // Research
  ChWorker = 4,    // AssignGas
  ChCount = 5
};

struct DemandSet
{
  bool filled[ChCount];
  Demand slots[ChCount];
  DemandSet()
  {
    for (int i = 0; i < ChCount; ++i) filled[i] = false;
  }
};

struct PlayerState
{
  int frame;
  double seconds;

  int minerals;
  int gas;
  double supplyUsed;
  double supplyTotal;
  double supplyLeft;
  int workers;
  double armySupply;
  double enemyArmySupplyVisible;
  double enemyAirSupplyVisible;
  double enemyAirSupplyPeak;
  int recentMutalisks = 0;
  int lastMutaliskFrame = -10000;
  bool enemyHasTerran;
  bool enemyHasProtoss;
  bool enemyHasZerg;
  bool enemyHasCapitalMech;
  int threatLevel;

  double lastDamagedSelf;
  double lastDamagedAlly;
  double lastDamagedAny;
  BWAPI::Position lastDamagedSelfPos;
  bool lastDamagedSelfPosValid;
  BWAPI::Position lastDamagedAllyPos;
  bool lastDamagedAllyPosValid;
  std::vector<BWAPI::Position> allyDepotPos;
  int homeAlertUntil = -1;
  BWAPI::Position homeAlertPos = BWAPI::Positions::None;

  bool allyExists;
  BWAPI::TilePosition selfBase;
  BWAPI::TilePosition allyBase;
  BWAPI::TilePosition enemyBase;
  BWAPI::Position allyPos;
  bool allyPosValid;

  std::string mode;
  Order order;
  std::map<std::string, Json> vars;

  std::string playerOrder;
  double playerOrderAt;

  // ---- read-only snapshot additions (sampled once per tickPlan, shared by all channels) ----
  int mineralWorkers;
  int gasWorkers;
  int idleWorkers;
  int localMineralPatches;  // live mineral patches around own completed depots
  int localGeysers;         // geysers/refineries around own completed depots
  int optimalWorkers;       // saturation target: 2 * localMineralPatches + 3 * localGeysers
  std::vector<int> baseWorkerCounts;  // completed own workers near each completed own depot
  std::map<int, int> allCount;   // UnitType id -> owned count (completed + incomplete + production queue / eggs)
  std::map<int, int> doneCount;  // UnitType id -> completed count only
  std::set<int> techDone;        // completed TechType ids
  std::set<int> upgradeDone;     // UpgradeType ids with level > 0
  std::map<int, int> upgradeLevel;  // UpgradeType id -> current completed level (1..3)
  std::set<int> researchingTechs;
  std::set<int> upgradingUpgrades;
  std::vector<BWAPI::Unit> combatUnits;         // completed own combat units
  std::vector<BWAPI::Unit> unfinishedBuildings; // own incomplete buildings (resume if stalled)
  std::vector<BWAPI::Position> ownDepotPos;     // centers of own resource depots (main + expansions)
  BWAPI::Position armyCenter;
  bool armyCenterValid;
  std::vector<BWAPI::Position> visibleEnemyPos; // visible enemy units & buildings

  // static map data (sampled once per game)
  std::vector<BWAPI::TilePosition> allStartLocations;
  struct MineralSpot
  {
    BWAPI::TilePosition tile;
    BWAPI::Position pos;
  };
  std::vector<MineralSpot> mineralSpots;

  // expansion candidates (validated free sites, nearest to our main base first)
  struct ExpansionSite
  {
    BWAPI::TilePosition tile;
    BWAPI::Position pos;
    int mineralsNear;
    int gasNear;
    double distFromMain;
  };
  std::vector<ExpansionSite> expansionSites;

  int countAll(BWAPI::UnitType t) const
  {
    const std::map<int, int>::const_iterator it = allCount.find(t.getID());
    return it == allCount.end() ? 0 : it->second;
  }
  int countDone(BWAPI::UnitType t) const
  {
    const std::map<int, int>::const_iterator it = doneCount.find(t.getID());
    return it == doneCount.end() ? 0 : it->second;
  }
  bool hasTech(BWAPI::TechType t) const { return techDone.find(t.getID()) != techDone.end(); }
  bool isResearchingTech(BWAPI::TechType t) const { return researchingTechs.find(t.getID()) != researchingTechs.end(); }
  bool hasUpgrade(BWAPI::UpgradeType u) const { return upgradeDone.find(u.getID()) != upgradeDone.end(); }
  int upgradeLevelOf(BWAPI::UpgradeType u) const
  {
    const std::map<int, int>::const_iterator it = upgradeLevel.find(u.getID());
    return it == upgradeLevel.end() ? 0 : it->second;
  }
  bool isUpgradingUpgrade(BWAPI::UpgradeType u) const { return upgradingUpgrades.find(u.getID()) != upgradingUpgrades.end(); }

  PlayerState();
};

// Block runtime: owns plan, blackboard, decision/production evaluators and executor.
class Runtime
{
public:
  Runtime();
  ~Runtime();

  // AIModule callbacks forwarded here.
  void onStart();
  void onFrame();
  void onEnd(bool isWinner);
  void onSendText(const std::string& text);
  void onReceiveText(BWAPI::Player player, const std::string& text);
  void onPlayerLeft(BWAPI::Player player);
  void onUnitDestroy(BWAPI::Unit unit);

  // Accessors used by Executor and race strategies.
  PlayerState& bb() { return bb_; }
  const PlayerState& bb() const { return bb_; }
  IRaceStrategy& raceStrategy() { return *raceStrategy_; }
  const IRaceStrategy& raceStrategy() const { return *raceStrategy_; }
  void logLine(const std::string& msg);
  void logOnce(const std::string& key, const std::string& msg);
  int countOwn(BWAPI::UnitType type, bool includePending);
  bool prereqsMet(BWAPI::UnitType type);
  bool hasIdleProducerFor(BWAPI::UnitType type);
  void pendingBuildCost(int& outMinerals, int& outGas) const;
  int effectiveGasWorkerCap(int activeRefineries, double perGas) const;
  int refineryWorkerCap(BWAPI::Unit ref, double basePerGas = 3.0) const;
  bool footprintHasCreep(const BWAPI::TilePosition& tile, BWAPI::UnitType type) const;
  int groundDistTiles(const BWAPI::TilePosition& tp, int w = 1, int h = 1) const;

  // APM throttling & mode control.
  bool allowAction(ApmPriority prio);
  void commitAction();
  void setApmMode(const std::string& mode, int cap, bool announce);
  const ApmLimiter& apmLimiter() const { return apm_; }

  // Strict placement check for a building footprint: map bounds, buildable terrain, canBuildHere
  // (resources / creep / existing buildings), AND no ground unit standing on any footprint tile.
  // For refineries the vespene geyser itself is allowed on the footprint.
  bool isFootprintFree(const BWAPI::TilePosition& tile, BWAPI::UnitType type, bool isRefinery) const;

  // Expansion site cache (state.expansionSites is recomputed only when invalidated and at
  // most once every ~7 seconds, so a missing expansion site never stalls the frame loop).
  void invalidateExpansionSites(int frame);
  int expandCacheFrame_;
  bool expandCacheValid_;
  int expandScoutFrame_;
  int lastWorkerTrainFrame_;
  int lastWorkerTransferFrame_;

  // Attack sweep state shared with Executor (persists the current sweep destination so the
  // army does not oscillate between the base target and a sweep point).
  BWAPI::Position attackSweep_;
  bool attackSweepValid_;
  bool attackSearching_;
  std::vector<BWAPI::Position> attackVisited_;
  int attackSweepSetFrame_;
  size_t airSweepCursor_;

  // Base-defense hysteresis: keeps defenders committed to the last contact / under-attack
  // building for a few seconds so units do not ping-pong between the front and rally point.
  BWAPI::Position defendAnchor_;
  int defendAnchorUntilFrame_;
  BWAPI::Position allyRescuePos_;
  int allyRescueUntilFrame_;

  // 2-squad wave reinforcement & high-ground cohesion staging (prevents 1-by-1 trickle attacks).
  std::set<int> strikeSquadIds_;
  int strikeContactId_ = -1;
  GroundRoute groundRoute_;
  int nextDetourLogFrame_ = 0;
  std::map<int, int> disengageUntil_;  // Keep squad orders from overriding a short tactical withdrawal.
  std::map<int, int> gasWorkerCooldownUntil_;
  std::map<int, int> refineryAssignFrame_;
  std::set<int> mapControlVultureIds_;
  std::set<int> combatRepairScvIds_;
  int nukeGhostId_;
  std::string terranDoctrine_;
  int lastDoctrineSwitchFrame_;
  struct SeenEnemyUnit { BWAPI::UnitType type; int lastSeenFrame; };
  std::map<int, SeenEnemyUnit> seenEnemyTerranUnits_;
  std::string tvtEnemyStyle_;
  int lastTvtStyleSwitchFrame_;
  bool nukeEasterEggRolled_;
  StrikePhase strikePhase_;
  BWAPI::Position strikeRallyPos_;
  int strikeRegroupUntilFrame_;
  int strikeNextRegroupFrame_;
  int elasticRetreatUntilFrame_;
  BWAPI::Position elasticRetreatPos_;
  int strikeFlankSign_;
  double lastStrikeSupply_;
  double lastReserveSupply_;
  BWAPI::Position homeGuardPos_;
  int homeGuardCacheFrame_;
  size_t homeGuardDepotCount_;
  BWAPI::Position forwardAnchorPos_;
  int forwardAnchorFrame_;
  int forwardScvId_;
  int expandBuilderId_ = -1;
  BWAPI::TilePosition expandBuilderTile_ = BWAPI::TilePositions::None;
  int expandBuilderUntilFrame_ = 0;
  int rescueProbeId_ = -1;  // Reserved for Shuttle pickup until unloaded.
  struct DropTeam
  {
    int shuttle = -1, reaver = -1;
    int readyFrame = 0, nextFrame = 0;
  };
  DropTeam drops_[2];
  struct ThubanState
  {
    bool active = false, fleet = false;
    int heavyAAUntil = 0;
    int gateTarget = 0, pressureSince = -1;
    int nextDropCheck = 0;
    double support = 85;
    std::set<int> relief;
    bool fielded100 = false;
    int rebuildSince = -1, lowSupply = 0;
  } thuban_;
  int arbiterGasReserve_ = 0;
  BWAPI::Position stormPos_ = BWAPI::Positions::None;
  int stormFrame_ = -10000;
  BWAPI::UnitType priorityProduction_ = BWAPI::UnitTypes::None;

  std::string matchSelfName_;
  std::string matchSelfRace_;       // "Terran" / "Zerg" / "Protoss" / "Unknown"
  std::string matchSelfRaceShort_;  // "T" / "Z" / "P" / "U"
  std::string matchMapName_;
  bwai::Opening bwaiOpening_;
  bool matchRecorded_;

  // Opening worker scouts (7 workers: 1 scout; >6-player maps at 10 workers: 2nd scout).
  struct OpeningScout
  {
    int workerId;
    std::vector<BWAPI::TilePosition> route;
    size_t routeIdx;
    bool returning;
    OpeningScout() : workerId(-1), routeIdx(0), returning(false) {}
  };
  std::vector<OpeningScout> openingScouts_;
  std::set<int> militiaWorkerIds_;
  int scoutCountDispatched_;
  BWAPI::TilePosition confirmedEnemyBase_;
  bool enemyBaseConfirmed_;

  // Anti-contention: workers already dispatched to construct something. The structure does not
  // exist until the SCV/Probe arrives, so without this reservation every evaluation would send
  // yet another worker to the same site. countOwn(includePending=true) counts these entries;
  // entries are reconciled in sample() once the building appears or the order is canceled.
  struct PendingBuild
  {
    BWAPI::UnitType type;
    BWAPI::TilePosition tile;
    int workerId;
    int startFrame;
    std::string label;
  };
  std::vector<PendingBuild> pendingBuilds_;

  // Build-failure memory: a tile that just failed (occupied / unbuildable) is skipped for a
  // while, and a build demand that could not be placed is cooled down briefly so it does not
  // starve the other build items queued behind it in the same channel.
  // ---- black-box debugging support ----
  // Event ring buffer (scai.log lines + command trace) is dumped to
  // bwapi-data/write/blackbox.json every state export and on game end; per-channel executor
  // state is mirrored here by Executor::tick so the snapshot shows in-flight demands/retries.
  struct ChannelDebug
  {
    bool active;
    std::string label;
    int nextFrame;
    ChannelDebug() : active(false), nextFrame(0) {}
  };
  ChannelDebug channelDebug[ChCount];
  void recordEvent(const std::string& msg);

  struct BlockedTile
  {
    BWAPI::TilePosition tile;
    int untilFrame;
  };
  std::vector<BlockedTile> blockedTiles_;
  std::map<std::string, int> buildLabelCooldown_;
  void blockBuildAttempt(const std::string& label, const BWAPI::TilePosition& tile, int frame, int cooldownFrames = 60);
  bool isTileBlocked(const BWAPI::TilePosition& tile) const;
  bool isBuildLabelCoolingDown(const std::string& label) const;

  struct BattleRecord
  {
    int id;
    int startFrame;
    int lastFrame;
    int startSec;
    int endSec;
    double sumX;
    double sumY;
    int events;
    std::string zone;
    std::string mode;
    std::string order;
    std::string strikePhase;
    BWAPI::TilePosition armyCenterTile;
    BWAPI::TilePosition strikeCenterTile;
    BWAPI::TilePosition homeGuardTile;
    double strikeSupply;
    double reserveSupply;
    double initLocalSelfSup;
    double initLocalAllySup;
    double initLocalEnemySup;
    double peakLocalSelfSup;
    double peakLocalAllySup;
    double peakLocalEnemySup;
    int lastPeakScanFrame;
    std::map<std::string, int> initSelfComp;
    std::map<std::string, int> initEnemyComp;
    int selfLostM;
    int selfLostG;
    double selfLostSup;
    int selfWorkersLost;
    int selfBasesLost;
    int allyLostM;
    int allyLostG;
    double allyLostSup;
    int allyWorkersLost;
    int allyBasesLost;
    int enemyLostM;
    int enemyLostG;
    double enemyLostSup;
    int enemyWorkersLost;
    int enemyBasesLost;
    std::map<std::string, int> selfLostUnits;
    std::map<std::string, int> enemyLostUnits;
    bool finalized;
    bool logged;
    BattleRecord()
      : id(0), startFrame(0), lastFrame(0), startSec(0), endSec(0),
        sumX(0.0), sumY(0.0), events(0),
        armyCenterTile(BWAPI::TilePositions::None),
        strikeCenterTile(BWAPI::TilePositions::None),
        homeGuardTile(BWAPI::TilePositions::None),
        strikeSupply(0.0), reserveSupply(0.0),
        initLocalSelfSup(0.0), initLocalAllySup(0.0), initLocalEnemySup(0.0),
        peakLocalSelfSup(0.0), peakLocalAllySup(0.0), peakLocalEnemySup(0.0),
        lastPeakScanFrame(-100000),
        selfLostM(0), selfLostG(0), selfLostSup(0.0), selfWorkersLost(0), selfBasesLost(0),
        allyLostM(0), allyLostG(0), allyLostSup(0.0), allyWorkersLost(0), allyBasesLost(0),
        enemyLostM(0), enemyLostG(0), enemyLostSup(0.0), enemyWorkersLost(0), enemyBasesLost(0),
        finalized(false), logged(false)
    {}
  };

  struct TimelinePoint
  {
    int sec;
    int minerals;
    int gas;
    int supplyUsed;
    int supplyTotal;
    int workers;
    int mineralWorkers;
    int gasWorkers;
    int bases;
    int refineries;
    std::string mode;
    std::string order;
    std::string strikePhase;
    double armySupply;
    double strikeSupply;
    double reserveSupply;
    BWAPI::TilePosition armyCenterTile;
    BWAPI::TilePosition homeGuardTile;
    int cumSelfLostM;
    int cumSelfLostG;
    int cumEnemyLostM;
    int cumEnemyLostG;
    std::vector<int> baseWorkers;
    std::map<std::string, int> armyComp;
    TimelinePoint()
      : sec(0), minerals(0), gas(0), supplyUsed(0), supplyTotal(0),
        workers(0), mineralWorkers(0), gasWorkers(0), bases(0), refineries(0),
        armySupply(0.0), strikeSupply(0.0), reserveSupply(0.0),
        armyCenterTile(BWAPI::TilePositions::None),
        homeGuardTile(BWAPI::TilePositions::None),
        cumSelfLostM(0), cumSelfLostG(0), cumEnemyLostM(0), cumEnemyLostG(0)
    {}
  };

private:
  // Match-report data only. Individual kill credit comes from BWAPI counters,
  // never from assigning all enemy deaths to the reporting bot.
  struct PlayerReview : bwai::Identity
  {
    std::string side;
    int lostM = 0, lostG = 0, workersLost = 0, basesLost = 0;
    int kills = 0, deaths = 0;
    double killedValue = 0, deadValue = 0, peakArmy = 0;
    std::map<int, int> visits;
    std::map<int, BWAPI::TilePosition> lastPositions;
  };
  std::map<int, PlayerReview> reviewPlayers_;
  std::string reviewTerrain_;
  int nextReviewFrame_ = 0;
  void sampleReview();
  std::vector<BattleRecord> battles_;
  std::vector<TimelinePoint> timeline_;
  int nextBattleId_;
  int lastTimelineSec_;
  int lastReportExportFrame_;
  int cumSelfLostM_;
  int cumSelfLostG_;
  int cumSelfWorkersLost_;
  int cumSelfBasesLost_;
  double cumSelfLostSup_;
  int cumAllyLostM_;
  int cumAllyLostG_;
  double cumAllyLostSup_;
  int cumEnemyLostM_;
  int cumEnemyLostG_;
  int cumEnemyWorkersLost_;
  int cumEnemyBasesLost_;
  double cumEnemyLostSup_;

  void updateBattleTelemetry();
  void recordTimelinePoint(int sec);
  void exportMatchReport(bool isFinal, bool isWinner);

  // plan
  bool reloadPlanIfChanged();
  bool reloadRuntimeConfigIfChanged(bool announce);
  bool loadPlanFile();
  void tickPlan();
  void sample();
  void refreshExpansionSites();
  void ensureGroundDistFromMain(const BWAPI::TilePosition& origin);
  void exportStateSnapshot();
  void exportBlackBox();
  void captureMatchParticipants();
  void readBwaiAnnouncements();
  bool identifyBwai(int playerId, const std::string& message);
  std::string participantList(const char* side, std::string* races = nullptr) const;
  void updateParticipantRaces();
  void recordMatchResult(bool isWinner);
  void rebuildMatchRecordsJson();
  void resetRuntime();

  // evaluators
  double evalExpr(const Json& e, double def) const;
  bool evalCond(const Json& node);
  bool runDecision(const Json& node, const std::string& path);
  bool runDecisionList(const Json& list, const std::string& path);
  bool evalProdList(const Json& list, const std::string& path, DemandSet& out);
  bool evalProd(const Json& node, const std::string& path, DemandSet& out);
  bool evalLeaf(const Json& node, Demand& out);

  // helpers
  BWAPI::UnitType resolveUnitTypeSafe(const std::string& name) const;
  bool canBuildStructure(BWAPI::UnitType type);
  bool hasProducerFor(BWAPI::UnitType type);
  bool hasIdleResearchBuilding(BWAPI::UnitType producer) const;
  void warnOnce(const std::string& key, const std::string& msg);
  void handleChatCommand(const std::string& text);
  void parsePlayerOrder(const std::string& text, double now);

  // state
  Json plan_;
  bool planValid_;
  std::string planPath_;
  unsigned long long planMtime_;
  bool planMissingLogged_;
  ApmLimiter apm_;
  std::string runtimeConfigPath_;
  unsigned long long runtimeConfigMtime_;
  Profile profile_;
  int evalEvery_;
  PlayerState bb_;
  Executor* exec_;
  std::unique_ptr<IRaceStrategy> raceStrategy_;
  std::set<std::string> warned_;
  std::map<std::string, double> nodeLastRun_;
  std::map<int, int> lastHp_;
  std::map<int, int> enemyBcSeenFrame_;
  std::map<int, int> enemyHeavyAirSeenFrame_;
  std::set<std::string> onceLogged_;
  std::string lastDemandLog_;
  bool firstTickLogged_;
  int snapshotCounter_;
  std::vector<std::string> eventRing_;
  std::vector<int> groundDistFromMain_;
  int groundDistW_;
  int groundDistH_;
  BWAPI::TilePosition groundDistOrigin_;
};
}  // namespace scai
