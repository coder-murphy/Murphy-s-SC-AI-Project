#include "Runtime.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "Executor.h"
#include "ProtossDefense.h"
#include "ProtossExpansion.h"
#include "ProtossArbiter.h"
#include "ProtossProduction.h"
#include "RaceStrategyFactory.h"

namespace scai
{
namespace
{
const char* kLogPath = "bwapi-data/write/scai.log";
const char* kErrPath = "bwapi-data/write/plan-errors.log";
const char* kMatchHistoryPath = "bwapi-data/write/match-history.jsonl";
const char* kMatchRecordsPath = "bwapi-data/write/match-records.json";
const char* kLastMatchReportPath = "bwapi-data/write/last-match-report.json";
const char* kReportsDir = "bwapi-data/write/reports";
const char* kPlanDir = "bwapi-data/AI/plans/";
const char* kRuntimeConfigPath = "bwapi-data/AI/runtime-config.json";
const double kPlayerOrderTtl = 60.0;

const char* kWeightIds[Profile::DimCount] = {
  "economy", "expansion", "tech", "army", "aggression", "defense", "support"
};

double clampWeight(double v)
{
  if (v < 0.0) return 0.0;
  if (v > 100.0) return 100.0;
  return v;
}

int weightIndex(const std::string& id)
{
  for (int i = 0; i < Profile::DimCount; ++i)
  {
    if (id == kWeightIds[i]) return i;
  }
  return -1;
}

std::string itos(size_t v)
{
  return std::to_string(static_cast<unsigned long long>(v));
}

std::string timeStamp()
{
  SYSTEMTIME st;
  GetLocalTime(&st);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
  return std::string(buf);
}

std::string isoTimestamp()
{
  SYSTEMTIME st;
  GetLocalTime(&st);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u:%02u",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  return std::string(buf);
}

std::string raceToFull(BWAPI::Race r)
{
  if (r == BWAPI::Races::Terran) return "Terran";
  if (r == BWAPI::Races::Zerg) return "Zerg";
  if (r == BWAPI::Races::Protoss) return "Protoss";
  return "Unknown";
}

std::string raceToShort(BWAPI::Race r)
{
  if (r == BWAPI::Races::Terran) return "T";
  if (r == BWAPI::Races::Zerg) return "Z";
  if (r == BWAPI::Races::Protoss) return "P";
  return "U";
}

void appendLog(const char* path, const std::string& msg)
{
  FILE* f = std::fopen(path, "a");
  if (!f) return;
  std::fprintf(f, "[%s] %s\n", timeStamp().c_str(), msg.c_str());
  std::fclose(f);
}

bool readFileAll(const std::string& path, std::string& out)
{
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
  const long sz = std::ftell(f);
  if (sz < 0) { std::fclose(f); return false; }
  std::fseek(f, 0, SEEK_SET);
  out.resize(static_cast<size_t>(sz));
  size_t got = 0;
  if (sz > 0) got = std::fread(&out[0], 1, static_cast<size_t>(sz), f);
  std::fclose(f);
  out.resize(got);
  return true;
}

bool fileMtime(const std::string& path, unsigned long long& out)
{
  WIN32_FILE_ATTRIBUTE_DATA data;
  if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)) return false;
  out = (static_cast<unsigned long long>(data.ftLastWriteTime.dwHighDateTime) << 32) |
        static_cast<unsigned long long>(data.ftLastWriteTime.dwLowDateTime);
  return true;
}

std::string trim(const std::string& s)
{
  size_t a = 0;
  const size_t n = s.size();
  while (a < n && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
  size_t b = n;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
  return s.substr(a, b - a);
}

std::string toLowerAscii(const std::string& s)
{
  std::string r = s;
  for (size_t i = 0; i < r.size(); ++i)
  {
    if (r[i] >= 'A' && r[i] <= 'Z') r[i] = static_cast<char>(r[i] - 'A' + 'a');
  }
  return r;
}

bool isCombatType(const BWAPI::UnitType& t)
{
  if (!t.isValid()) return false;
  if (t == BWAPI::UnitTypes::Unknown || t == BWAPI::UnitTypes::None) return false;
  if (t.isWorker() || t.isBuilding() || t.isAddon() || t.isBeacon() || t.isSpecialBuilding()) return false;
  if (t.supplyRequired() <= 0) return false;
  return true;
}

bool isAirThreatType(const BWAPI::UnitType& t)
{
  if (!t.isValid() || !t.isFlyer() || t.isBuilding()) return false;
  if (t == BWAPI::UnitTypes::Zerg_Overlord || t == BWAPI::UnitTypes::Protoss_Observer) return false;
  if (t == BWAPI::UnitTypes::Protoss_Interceptor || t == BWAPI::UnitTypes::Zerg_Cocoon) return false;
  return t.supplyRequired() > 0;
}

double tileDist(const BWAPI::TilePosition& a, const BWAPI::TilePosition& b)
{
  const double dx = static_cast<double>(a.x - b.x);
  const double dy = static_cast<double>(a.y - b.y);
  return std::sqrt(dx * dx + dy * dy);
}

BWAPI::Position tileCenterPos(const BWAPI::TilePosition& tp, int wTiles, int hTiles)
{
  BWAPI::Position p(tp);
  p.x += (wTiles * 32) / 2;
  p.y += (hTiles * 32) / 2;
  return p;
}

// Verifies that a 4x3 resource depot and a resource (mineral 2x1 / geyser 4x2) sit on the
// exact same ground elevation with no cliff wall or height change along the line between them.
bool isSameElevationLineClear(const BWAPI::TilePosition& depot, const BWAPI::TilePosition& resTile, int resW, int resH)
{
  if (!depot.isValid() || !resTile.isValid()) return false;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  if (depot.x < 0 || depot.y < 0 || depot.x + 3 >= mw || depot.y + 2 >= mh) return false;
  if (resTile.x < 0 || resTile.y < 0 || resTile.x >= mw || resTile.y >= mh) return false;

  const int depotLevel = BWAPI::Broodwar->getGroundHeight(depot.x + 1, depot.y + 1) / 2;
  if ((BWAPI::Broodwar->getGroundHeight(depot.x, depot.y) / 2) != depotLevel) return false;
  if ((BWAPI::Broodwar->getGroundHeight(depot.x + 3, depot.y) / 2) != depotLevel) return false;
  if ((BWAPI::Broodwar->getGroundHeight(depot.x, depot.y + 2) / 2) != depotLevel) return false;
  if ((BWAPI::Broodwar->getGroundHeight(depot.x + 3, depot.y + 2) / 2) != depotLevel) return false;
  if ((BWAPI::Broodwar->getGroundHeight(resTile.x, resTile.y) / 2) != depotLevel) return false;

  const BWAPI::Position dPos = tileCenterPos(depot, 4, 3);
  const BWAPI::Position rPos = tileCenterPos(resTile, resW, resH);
  if (!BWAPI::Broodwar->hasPath(dPos, rPos)) return false;

  const double ax = static_cast<double>(depot.x) + 2.0;
  const double ay = static_cast<double>(depot.y) + 1.5;
  const double bx = static_cast<double>(resTile.x) + static_cast<double>(resW) * 0.5;
  const double by = static_cast<double>(resTile.y) + static_cast<double>(resH) * 0.5;

  const int kSteps = 8;
  for (int s = 1; s < kSteps; ++s)
  {
    const double t = static_cast<double>(s) / static_cast<double>(kSteps);
    const int tx = static_cast<int>(ax + (bx - ax) * t);
    const int ty = static_cast<int>(ay + (by - ay) * t);
    if (tx < 0 || ty < 0 || tx >= mw || ty >= mh) return false;
    // Skip points inside the depot or resource footprints.
    if (tx >= depot.x && tx < depot.x + 4 && ty >= depot.y && ty < depot.y + 3) continue;
    if (tx >= resTile.x && tx < resTile.x + resW && ty >= resTile.y && ty < resTile.y + resH) continue;

    if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != depotLevel) return false;
    int walkableMini = 0;
    for (int wy = 0; wy < 4; ++wy)
      for (int wx = 0; wx < 4; ++wx)
        if (BWAPI::Broodwar->isWalkable(tx * 4 + wx, ty * 4 + wy)) ++walkableMini;
    if (walkableMini < 4) return false;
  }
  return true;
}

bool scalarEquals(const Json& a, const Json& b)
{
  if (a.isBool() && b.isBool()) return a.asBool() == b.asBool();
  if (a.isNumber() && b.isNumber()) return a.asNumber() == b.asNumber();
  if (a.isString() && b.isString()) return a.asString() == b.asString();
  return false;
}

int channelOfDemand(const Demand& d)
{
  switch (d.kind)
  {
    case DemandKind::TrainUnit:      return ChTrain;
    case DemandKind::BuildStructure: return (d.placement == BuildPlacement::Expansion) ? ChExpand : ChBuild;
    case DemandKind::Research:       return ChResearch;
    case DemandKind::AssignGas:      return ChWorker;
    default:                         return ChBuild;
  }
}

const char* channelName(int ch)
{
  switch (ch)
  {
    case ChTrain:    return "train";
    case ChBuild:    return "build";
    case ChExpand:   return "expand";
    case ChResearch: return "research";
    case ChWorker:   return "worker";
    default:         return "?";
  }
}

// Chat keywords may arrive either as ASCII or as GBK-encoded Chinese (StarCraft ANSI chat).
// The GBK bytes below are written as hex escapes to keep this source file ASCII-only.
const char* kKwAttack[]  = { "attack", "go", "\xBD\xF8" "\xB9\xA5" };                              // GBK: jin gong
const char* kKwDefend[]  = { "defend", "come back", "\xBB\xD8" "\xC0\xB4", "\xB7\xC0" "\xCA\xD8" }; // GBK: hui lai / fang shou
const char* kKwFollow[]  = { "follow", "\xB8\xFA" "\xCE\xD2" };                                     // GBK: gen wo
const char* kKwHold[]    = { "hold", "stop", "\xCD\xA3" };                                          // GBK: ting
const char* kKwAssist[]  = { "assist", "help", "\xD0\xAD" "\xB7\xC0" };                             // GBK: xie fang

template <size_t N>
bool containsAny(const std::string& text, const char* const (&words)[N])
{
  for (size_t i = 0; i < N; ++i)
  {
    if (text.find(words[i]) != std::string::npos) return true;
  }
  return false;
}
}  // namespace

// ---------------------------------------------------------------- Profile

Profile::Profile()
{
  for (int i = 0; i < DimCount; ++i) w[i] = 50.0;
}

double Profile::get(const std::string& id) const
{
  const int i = weightIndex(id);
  return (i >= 0) ? w[i] : 50.0;
}

// ---------------------------------------------------------------- PlayerState

PlayerState::PlayerState()
  : frame(0),
    seconds(0.0),
    minerals(0),
    gas(0),
    supplyUsed(0),
    supplyTotal(0),
    supplyLeft(0),
    workers(0),
    armySupply(0.0),
    enemyArmySupplyVisible(0.0),
    enemyAirSupplyVisible(0.0),
    enemyAirSupplyPeak(0.0),
    enemyHasTerran(false),
    enemyHasProtoss(false),
    enemyHasZerg(false),
    enemyHasCapitalMech(false),
    threatLevel(0),
    lastDamagedSelf(-1e9),
    lastDamagedAlly(-1e9),
    lastDamagedAny(-1e9),
    lastDamagedSelfPos(BWAPI::Positions::None),
    lastDamagedSelfPosValid(false),
    lastDamagedAllyPos(BWAPI::Positions::None),
    lastDamagedAllyPosValid(false),
    allyExists(false),
    selfBase(BWAPI::TilePositions::None),
    allyBase(BWAPI::TilePositions::None),
    enemyBase(BWAPI::TilePositions::None),
    allyPos(BWAPI::Positions::None),
    allyPosValid(false),
    mode("develop"),
    playerOrder("none"),
    playerOrderAt(-1e9),
    mineralWorkers(0),
    gasWorkers(0),
    idleWorkers(0),
    localMineralPatches(0),
    localGeysers(0),
    optimalWorkers(0),
    armyCenter(BWAPI::Positions::None),
    armyCenterValid(false)
{
}

// ---------------------------------------------------------------- ApmLimiter

ApmLimiter::ApmLimiter()
  : mode_("pro"),
    cap_(550),
    tokens_(0.0),
    lastRefillFrame_(0),
    droppedTotal_(0)
{
  tokens_ = maxBurst() * 0.5;
}

double ApmLimiter::maxBurst() const
{
  if (cap_ <= 0) return 1e9;
  return std::max(8.0, std::min(18.0, static_cast<double>(cap_) / 35.0));
}

void ApmLimiter::reset(int frame)
{
  actionFrames_.clear();
  droppedFrames_.clear();
  droppedTotal_ = 0;
  lastRefillFrame_ = frame;
  tokens_ = (cap_ > 0) ? (maxBurst() * 0.5) : 1e9;
}

void ApmLimiter::update(int frame)
{
  while (!actionFrames_.empty() && frame - actionFrames_.front() >= 1440)
    actionFrames_.pop_front();
  while (!droppedFrames_.empty() && frame - droppedFrames_.front() >= 1440)
    droppedFrames_.pop_front();
  if (cap_ > 0 && frame > lastRefillFrame_)
  {
    const double ratePerFrame = static_cast<double>(cap_) / 1440.0;
    tokens_ = std::min(maxBurst(), tokens_ + static_cast<double>(frame - lastRefillFrame_) * ratePerFrame);
  }
  if (frame > lastRefillFrame_ || frame < lastRefillFrame_)
    lastRefillFrame_ = frame;
}

void ApmLimiter::setMode(const std::string& mode, int cap, int frame)
{
  update(frame);
  const std::string low = toLowerAscii(trim(mode));
  if (low == "berserk" || low == "unlimit" || low == "unlimited" || cap <= 0)
  {
    mode_ = "berserk";
    cap_ = 0;
    tokens_ = 1e9;
    return;
  }
  if (low == "normal")
  {
    mode_ = "normal";
    cap_ = (cap > 0) ? cap : 300;
  }
  else if (low == "pro")
  {
    mode_ = "pro";
    cap_ = (cap > 0) ? cap : 550;
  }
  else
  {
    cap_ = cap;
    mode_ = (cap <= 350) ? "normal" : ((cap <= 700) ? "pro" : "custom");
  }
  const double mb = maxBurst();
  if (tokens_ > mb) tokens_ = mb * 0.5;
  if (tokens_ < 0.0) tokens_ = 0.0;
}

bool ApmLimiter::allow(int frame, ApmPriority prio)
{
  update(frame);
  if (cap_ <= 0) return true;
  const int win = static_cast<int>(actionFrames_.size());
  const double mb = maxBurst();
  bool ok = false;
  switch (prio)
  {
    case ApmPriority::Critical:
      ok = (tokens_ >= 1.0 && win < cap_);
      break;
    case ApmPriority::Standard:
      ok = (tokens_ >= std::max(1.0, mb * 0.20) && win < (cap_ * 92) / 100);
      break;
    case ApmPriority::Micro:
      ok = (tokens_ >= std::max(1.5, mb * 0.45) && win < (cap_ * 80) / 100);
      break;
  }
  if (!ok)
  {
    droppedFrames_.push_back(frame);
    ++droppedTotal_;
  }
  return ok;
}

void ApmLimiter::commit(int frame)
{
  update(frame);
  actionFrames_.push_back(frame);
  if (cap_ > 0)
    tokens_ = std::max(0.0, tokens_ - 1.0);
}

int ApmLimiter::currentApm(int frame)
{
  update(frame);
  if (actionFrames_.empty()) return 0;
  if (frame < 1440)
  {
    const int denom = (frame > 120) ? frame : 120;
    return static_cast<int>(static_cast<double>(actionFrames_.size()) * 1440.0 / static_cast<double>(denom) + 0.5);
  }
  return static_cast<int>(actionFrames_.size());
}

int ApmLimiter::droppedWindow(int frame)
{
  update(frame);
  return static_cast<int>(droppedFrames_.size());
}

// ---------------------------------------------------------------- Runtime lifecycle

Runtime::Runtime()
  : planValid_(false),
    planMtime_(0ULL),
    planMissingLogged_(false),
    runtimeConfigPath_(kRuntimeConfigPath),
    runtimeConfigMtime_(0ULL),
    evalEvery_(12),
    exec_(new Executor()),
    raceStrategy_(RaceStrategyFactory::createStrategyFromRace("terran")),
    firstTickLogged_(false)
{
  lastDemandLog_.clear();
  expandCacheFrame_ = -100000;
  expandCacheValid_ = false;
  expandScoutFrame_ = -100000;
  lastWorkerTrainFrame_ = -100000;
  lastWorkerTransferFrame_ = -100000;
  attackSweep_ = BWAPI::Positions::None;
  attackSweepValid_ = false;
  attackSearching_ = false;
  attackSweepSetFrame_ = -100000;
  airSweepCursor_ = 0;
  defendAnchor_ = BWAPI::Positions::None;
  defendAnchorUntilFrame_ = 0;
  allyRescuePos_ = BWAPI::Positions::None;
  allyRescueUntilFrame_ = 0;
  strikeSquadIds_.clear();
  mapControlVultureIds_.clear();
  combatRepairScvIds_.clear();
  nukeGhostId_ = -1;
  terranDoctrine_ = "mech";
  lastDoctrineSwitchFrame_ = -100000;
  seenEnemyTerranUnits_.clear();
  tvtEnemyStyle_ = "standard";
  lastTvtStyleSwitchFrame_ = -100000;
  nukeEasterEggRolled_ = false;
  strikePhase_ = StrikePhase::Idle;
  strikeRallyPos_ = BWAPI::Positions::None;
  strikeRegroupUntilFrame_ = 0;
  strikeNextRegroupFrame_ = 0;
  elasticRetreatUntilFrame_ = 0;
  elasticRetreatPos_ = BWAPI::Positions::None;
  strikeFlankSign_ = 1;
  lastStrikeSupply_ = 0.0;
  lastReserveSupply_ = 0.0;
  homeGuardPos_ = BWAPI::Positions::None;
  homeGuardCacheFrame_ = -100000;
  homeGuardDepotCount_ = 0;
  forwardAnchorPos_ = BWAPI::Positions::None;
  forwardAnchorFrame_ = -100000;
  forwardScvId_ = -1;
  expandBuilderId_ = -1;
  expandBuilderTile_ = BWAPI::TilePositions::None;
  expandBuilderUntilFrame_ = 0;
  matchRecorded_ = false;
  openingScouts_.clear();
  militiaWorkerIds_.clear();
  scoutCountDispatched_ = 0;
  confirmedEnemyBase_ = BWAPI::TilePositions::None;
  nextBattleId_ = 1;
  lastTimelineSec_ = 0;
  lastReportExportFrame_ = -100000;
  cumSelfLostM_ = 0;
  cumSelfLostG_ = 0;
  cumSelfWorkersLost_ = 0;
  cumSelfBasesLost_ = 0;
  cumSelfLostSup_ = 0.0;
  cumAllyLostM_ = 0;
  cumAllyLostG_ = 0;
  cumAllyLostSup_ = 0.0;
  cumEnemyLostM_ = 0;
  cumEnemyLostG_ = 0;
  cumEnemyWorkersLost_ = 0;
  cumEnemyBasesLost_ = 0;
  cumEnemyLostSup_ = 0.0;
  enemyBaseConfirmed_ = false;
  snapshotCounter_ = 0;
  groundDistW_ = 0;
  groundDistH_ = 0;
  groundDistOrigin_ = BWAPI::TilePositions::None;
}

Runtime::~Runtime()
{
  delete exec_;
  exec_ = nullptr;
}

void Runtime::logLine(const std::string& msg)
{
  appendLog(kLogPath, msg);
  recordEvent(msg);
}

// Pushes one timestamped line into the in-memory black-box ring buffer (no disk write here;
// exportBlackBox() flushes it to blackbox.json). Used for the command trace & state events.
void Runtime::recordEvent(const std::string& msg)
{
  const std::string line = "[" + timeStamp() + "] " + msg;
  eventRing_.push_back(line);
  if (eventRing_.size() > 200) eventRing_.erase(eventRing_.begin());
}

void Runtime::warnOnce(const std::string& key, const std::string& msg)
{
  if (warned_.insert(key).second)
  {
    appendLog(kErrPath, "warn: " + msg);
  }
}

void Runtime::logOnce(const std::string& key, const std::string& msg)
{
  if (onceLogged_.insert(key).second) logLine(msg);
}

void Runtime::invalidateExpansionSites(int frame)
{
  expandCacheValid_ = false;
  expandCacheFrame_ = frame;
}

void Runtime::blockBuildAttempt(const std::string& label, const BWAPI::TilePosition& tile, int frame, int cooldownFrames)
{
  // prune expired entries
  for (size_t i = 0; i < blockedTiles_.size(); )
  {
    if (blockedTiles_[i].untilFrame <= frame) blockedTiles_.erase(blockedTiles_.begin() + static_cast<std::ptrdiff_t>(i));
    else ++i;
  }
  if (tile.isValid())
  {
    bool found = false;
    for (size_t i = 0; i < blockedTiles_.size(); ++i)
    {
      if (tileDist(blockedTiles_[i].tile, tile) < 2.0) { blockedTiles_[i].untilFrame = frame + 240; found = true; break; }
    }
    if (!found)
    {
      BlockedTile bt;
      bt.tile = tile;
      bt.untilFrame = frame + 240;  // 10 seconds
      blockedTiles_.push_back(bt);
    }
  }
  if (!label.empty()) buildLabelCooldown_[label] = frame + (cooldownFrames > 0 ? cooldownFrames : 60);  // default 2.5s
}

bool Runtime::isTileBlocked(const BWAPI::TilePosition& tile) const
{
  for (size_t i = 0; i < blockedTiles_.size(); ++i)
  {
    if (blockedTiles_[i].untilFrame > bb_.frame && tileDist(blockedTiles_[i].tile, tile) < 2.0) return true;
  }
  return false;
}

bool Runtime::isBuildLabelCoolingDown(const std::string& label) const
{
  const std::map<std::string, int>::const_iterator it = buildLabelCooldown_.find(label);
  return it != buildLabelCooldown_.end() && it->second > bb_.frame;
}

void Runtime::resetRuntime()
{
  plan_ = Json();
  planValid_ = false;
  planMtime_ = 0ULL;
  planMissingLogged_ = false;
  runtimeConfigMtime_ = 0ULL;
  apm_.reset(0);
  profile_ = Profile();
  evalEvery_ = 12;
  bb_ = PlayerState();
  groundRoute_ = GroundRoute();
  strikeContactId_ = -1;
  nextDetourLogFrame_ = 0;
  disengageUntil_.clear();
  gasWorkerCooldownUntil_.clear();
  refineryAssignFrame_.clear();
  warned_.clear();
  nodeLastRun_.clear();
  lastHp_.clear();
  enemyBcSeenFrame_.clear();
  enemyHeavyAirSeenFrame_.clear();
  onceLogged_.clear();
  lastDemandLog_.clear();
  firstTickLogged_ = false;
  expandCacheFrame_ = -100000;
  expandCacheValid_ = false;
  expandScoutFrame_ = -100000;
  lastWorkerTrainFrame_ = -100000;
  lastWorkerTransferFrame_ = -100000;
  attackSweep_ = BWAPI::Positions::None;
  attackSweepValid_ = false;
  attackSearching_ = false;
  attackVisited_.clear();
  attackSweepSetFrame_ = -100000;
  airSweepCursor_ = 0;
  defendAnchor_ = BWAPI::Positions::None;
  defendAnchorUntilFrame_ = 0;
  allyRescuePos_ = BWAPI::Positions::None;
  allyRescueUntilFrame_ = 0;
  strikeSquadIds_.clear();
  mapControlVultureIds_.clear();
  combatRepairScvIds_.clear();
  nukeGhostId_ = -1;
  terranDoctrine_ = "mech";
  lastDoctrineSwitchFrame_ = -100000;
  seenEnemyTerranUnits_.clear();
  tvtEnemyStyle_ = "standard";
  lastTvtStyleSwitchFrame_ = -100000;
  nukeEasterEggRolled_ = false;
  strikePhase_ = StrikePhase::Idle;
  strikeRallyPos_ = BWAPI::Positions::None;
  strikeRegroupUntilFrame_ = 0;
  strikeNextRegroupFrame_ = 0;
  elasticRetreatUntilFrame_ = 0;
  elasticRetreatPos_ = BWAPI::Positions::None;
  strikeFlankSign_ = 1;
  lastStrikeSupply_ = 0.0;
  lastReserveSupply_ = 0.0;
  homeGuardPos_ = BWAPI::Positions::None;
  homeGuardCacheFrame_ = -100000;
  homeGuardDepotCount_ = 0;
  forwardAnchorPos_ = BWAPI::Positions::None;
  forwardAnchorFrame_ = -100000;
  forwardScvId_ = -1;
  expandBuilderId_ = -1;
  expandBuilderTile_ = BWAPI::TilePositions::None;
  expandBuilderUntilFrame_ = 0;
  rescueProbeId_ = -1;
  drops_[0] = drops_[1] = {};
  thuban_ = {};
  arbiterGasReserve_ = 0;
  stormPos_ = BWAPI::Positions::None;
  stormFrame_ = -10000;
  priorityProduction_ = BWAPI::UnitTypes::None;
  matchSelfName_.clear();
  matchSelfRace_.clear();
  matchSelfRaceShort_.clear();
  matchMapName_.clear();
  reviewPlayers_.clear();
  bwaiOpening_ = bwai::Opening();
  battles_.clear();
  timeline_.clear();
  nextBattleId_ = 1;
  lastTimelineSec_ = 0;
  lastReportExportFrame_ = -100000;
  cumSelfLostM_ = 0;
  cumSelfLostG_ = 0;
  cumSelfWorkersLost_ = 0;
  cumSelfBasesLost_ = 0;
  cumSelfLostSup_ = 0.0;
  cumAllyLostM_ = 0;
  cumAllyLostG_ = 0;
  cumAllyLostSup_ = 0.0;
  cumEnemyLostM_ = 0;
  cumEnemyLostG_ = 0;
  cumEnemyWorkersLost_ = 0;
  cumEnemyBasesLost_ = 0;
  cumEnemyLostSup_ = 0.0;
  matchRecorded_ = false;
  openingScouts_.clear();
  militiaWorkerIds_.clear();
  scoutCountDispatched_ = 0;
  confirmedEnemyBase_ = BWAPI::TilePositions::None;
  nextBattleId_ = 1;
  lastTimelineSec_ = 0;
  lastReportExportFrame_ = -100000;
  cumSelfLostM_ = 0;
  cumSelfLostG_ = 0;
  cumSelfWorkersLost_ = 0;
  cumSelfBasesLost_ = 0;
  cumSelfLostSup_ = 0.0;
  cumAllyLostM_ = 0;
  cumAllyLostG_ = 0;
  cumAllyLostSup_ = 0.0;
  cumEnemyLostM_ = 0;
  cumEnemyLostG_ = 0;
  cumEnemyWorkersLost_ = 0;
  cumEnemyBasesLost_ = 0;
  cumEnemyLostSup_ = 0.0;
  enemyBaseConfirmed_ = false;
  pendingBuilds_.clear();
  blockedTiles_.clear();
  buildLabelCooldown_.clear();
  snapshotCounter_ = 0;
  eventRing_.clear();
  groundDistFromMain_.clear();
  groundDistW_ = 0;
  groundDistH_ = 0;
  groundDistOrigin_ = BWAPI::TilePositions::None;
  for (int i = 0; i < ChCount; ++i) channelDebug[i] = ChannelDebug();
  if (raceStrategy_) raceStrategy_->reset();
  if (exec_) exec_->reset();
}

bool Runtime::allowAction(ApmPriority prio)
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  return apm_.allow(frame, prio);
}

void Runtime::commitAction()
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  apm_.commit(frame);
}

void Runtime::setApmMode(const std::string& mode, int cap, bool announce)
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  apm_.setMode(mode, cap, frame);
  const std::string capStr = apm_.isUnlimited() ? "unlimited" : std::to_string(apm_.cap());
  logLine("apm -> " + apm_.mode() + " (" + capStr + ")");
  if (announce && !BWAPI::Broodwar->isReplay())
    BWAPI::Broodwar->sendTextEx(false, "[%s] APM mode -> %s (%s)", raceStrategy_->aiName(), apm_.mode().c_str(), capStr.c_str());
}

bool Runtime::reloadRuntimeConfigIfChanged(bool announce)
{
  unsigned long long mt = 0ULL;
  if (!fileMtime(runtimeConfigPath_, mt)) return false;
  if (mt == runtimeConfigMtime_) return false;
  runtimeConfigMtime_ = mt;

  std::string text;
  if (!readFileAll(runtimeConfigPath_, text)) return false;
  std::string perr;
  Json root = Json::parse(text, &perr);
  if (!root.isObject())
  {
    warnOnce("runtime-config:parse", "invalid JSON in " + runtimeConfigPath_ + ": " + perr);
    return false;
  }

  const std::string rawMode = toLowerAscii(trim(root.get("apmMode").asString()));
  int cap = root.get("apmCap").asInt(-1);
  if (rawMode == "berserk" || rawMode == "unlimit" || rawMode == "unlimited")
  {
    cap = 0;
  }
  else if (rawMode == "normal")
  {
    if (cap <= 0) cap = 300;
  }
  else if (rawMode == "pro")
  {
    if (cap <= 0) cap = 550;
  }
  else if (cap < 0)
  {
    return false;
  }

  const int frame = BWAPI::Broodwar->getFrameCount();
  const std::string prevMode = apm_.mode();
  const int prevCap = apm_.cap();
  const std::string effMode = rawMode.empty() ? (cap <= 0 ? "berserk" : (cap <= 350 ? "normal" : (cap <= 700 ? "pro" : "custom"))) : rawMode;
  setApmMode(effMode, cap, announce && (prevMode != effMode || prevCap != cap || frame > 0));
  return true;
}

void Runtime::onStart()
{
  resetRuntime();
  nukeEasterEggRolled_ = ((GetTickCount() % 4U) == 0U);
  if (BWAPI::Broodwar->self())
    raceStrategy_ = RaceStrategyFactory::createStrategyFromRace(BWAPI::Broodwar->self()->getRace());
  else
    raceStrategy_ = RaceStrategyFactory::createStrategyFromRace("terran");
  const std::string defaultPlan = std::string("coop_") + raceStrategy_->raceName();
  planPath_ = std::string(kPlanDir) + defaultPlan + ".json";
  reloadPlanIfChanged();
  reloadRuntimeConfigIfChanged(false);
  if (exec_) exec_->reset();
  const std::string apmDesc = apm_.isUnlimited()
                                  ? (apm_.mode() + " unlimited")
                                  : (apm_.mode() + " " + std::to_string(apm_.cap()));
  const char* aiName = raceStrategy_->aiName();
  logLine(std::string("ai started: ") + aiName + " (raceStrategy=" + raceStrategy_->raceName() + ", apm=" + apmDesc + ")");
  if (!BWAPI::Broodwar->isReplay())
  {
    captureMatchParticipants();
    if (planValid_)
      BWAPI::Broodwar->sendTextEx(false, "[%s] online! (plan: %s, apm: %s)", aiName, defaultPlan.c_str(), apmDesc.c_str());
    else
      BWAPI::Broodwar->sendTextEx(false, "[%s] plan not loaded (see bwapi-data/write/plan-errors.log)", aiName);
  }
  tickPlan();
}

void Runtime::onFrame()
{
  if (!BWAPI::Broodwar->self()) return;
  if (BWAPI::Broodwar->isReplay()) return;
  if (exec_) exec_->tick(*this);
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame <= bwai::Opening::lastFrame && frame % 4 == 0) readBwaiAnnouncements();
  if (frame % evalEvery_ == 0) tickPlan();
}

void Runtime::onEnd(bool isWinner)
{
  for (size_t i = 0; i < battles_.size(); ++i)
    battles_[i].finalized = true;
  updateBattleTelemetry();
  const int endSec = static_cast<int>(bb_.seconds);
  if (timeline_.empty() || timeline_.back().sec != endSec)
    recordTimelinePoint(endSec);
  logLine(std::string("game end, winner=") + (isWinner ? "yes" : "no"));
  if (!BWAPI::Broodwar->isReplay() && !matchRecorded_)
    recordMatchResult(isWinner);
  // Flush the final snapshot + black box + match report on game end.
  exportStateSnapshot();
  exportBlackBox();
  exportMatchReport(true, isWinner);
}

void Runtime::onPlayerLeft(BWAPI::Player player)
{
  if (!player) return;
  const auto it = reviewPlayers_.find(player->getID());
  logLine("player left: " + (it == reviewPlayers_.end() ? player->getName() : it->second.displayName()));
}

// ---------------------------------------------------------------- Plan loading

bool Runtime::reloadPlanIfChanged()
{
  unsigned long long mt = 0ULL;
  if (!fileMtime(planPath_, mt))
  {
    if (!planMissingLogged_)
    {
      planMissingLogged_ = true;
      appendLog(kErrPath, "plan file not found: " + planPath_);
    }
    return false;
  }
  planMissingLogged_ = false;
  if (mt == planMtime_) return false;
  planMtime_ = mt;
  return loadPlanFile();
}

bool Runtime::loadPlanFile()
{
  std::string text;
  if (!readFileAll(planPath_, text))
  {
    appendLog(kErrPath, "cannot read plan file: " + planPath_);
    return false;
  }

  std::string perr;
  Json root = Json::parse(text, &perr);
  if (!root.isObject())
  {
    appendLog(kErrPath, "invalid JSON in " + planPath_ + ": " + perr);
    return false;
  }
  if (!root.has("meta") || !root.has("profile") || !root.has("decision") || !root.has("production"))
  {
    appendLog(kErrPath, "plan missing required section (meta/profile/decision/production): " + planPath_);
    return false;
  }
  const Json& dec = root.get("decision");
  const Json& prod = root.get("production");
  if (!dec.isObject() || !dec.get("type").isString() || !prod.isObject() || !prod.get("type").isString())
  {
    appendLog(kErrPath, "plan decision/production must be objects with string 'type': " + planPath_);
    return false;
  }

  // Commit the new plan only after basic validation succeeded.
  plan_ = root;
  const Json& pf = plan_.get("profile");
  for (int i = 0; i < Profile::DimCount; ++i)
  {
    const Json& v = pf.get(kWeightIds[i]);
    profile_.w[i] = v.isNumber() ? clampWeight(v.asNumber()) : 50.0;
  }
  int ev = plan_.get("meta").get("evalEveryFrames").asInt(12);
  if (ev < 1) ev = 12;
  if (ev > 240) ev = 240;
  evalEvery_ = ev;
  planValid_ = true;
  nodeLastRun_.clear();

  std::string planName = plan_.get("meta").get("name").asString();
  logLine("plan loaded: " + planPath_ + " (name=" + planName + ", evalEvery=" + std::to_string(ev) + ")");
  return true;
}

// ---------------------------------------------------------------- PlayerState sampling

void Runtime::sample()
{
  PlayerState& b = bb_;
  b.frame = BWAPI::Broodwar->getFrameCount();
  b.seconds = static_cast<double>(b.frame) / 24.0;

  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;

  b.minerals = self->minerals();
  b.gas = self->gas();
  // BWAPI reports supply at 2x scale (so Zerglings = 1 instead of 0.5). Convert to real
  // in-game 1x supply (max 200) so plan thresholds match what players see in StarCraft.
  b.supplyUsed = static_cast<double>(self->supplyUsed()) * 0.5;
  b.supplyTotal = static_cast<double>(self->supplyTotal()) * 0.5;
  b.supplyLeft = b.supplyTotal - b.supplyUsed;

  // ---- rebuild snapshot collections ----
  b.localMineralPatches = 0;
  b.localGeysers = 0;
  b.optimalWorkers = 0;
  b.baseWorkerCounts.clear();
  b.allCount.clear();
  b.doneCount.clear();
  b.techDone.clear();
  b.upgradeDone.clear();
  b.upgradeLevel.clear();
  b.researchingTechs.clear();
  b.upgradingUpgrades.clear();
  b.combatUnits.clear();
  b.unfinishedBuildings.clear();
  b.ownDepotPos.clear();
  b.armyCenter = BWAPI::Positions::None;
  b.armyCenterValid = false;
  b.visibleEnemyPos.clear();

  int mineralWorkers = 0, gasWorkers = 0, idleWorkers = 0;
  double sx = 0.0, sy = 0.0;
  std::map<int, int> hpNow;
  const bool protoss = self->getRace() == BWAPI::Races::Protoss;
  std::vector<BWAPI::Position> damagedHomeAssets;

  // ---- own units: counts, pending queues, tech, workers, combat, damage ----
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    const BWAPI::UnitType t = u->getType();
    b.allCount[t.getID()] += 1;
    if (u->isCompleted()) b.doneCount[t.getID()] += 1;
    else if (t.isBuilding()) b.unfinishedBuildings.push_back(u);

    // Only inspect training queues on completed buildings actively training non-building units.
    // In StarCraft 1.16.1 / BWAPI 4.4.0, a worker's internal buildQueue (exposed via
    // getTrainingQueue()) can retain a building type even after a build order fails or is
    // canceled; counting it poisoned allCount for Supply Depot / Refinery / Command Center
    // and permanently stalled ensureSupply / ensureGas.
    if (t.isBuilding() && u->isCompleted() && u->isTraining())
    {
      const BWAPI::UnitType::list q = u->getTrainingQueue();
      for (BWAPI::UnitType::list::const_iterator it = q.begin(); it != q.end(); ++it)
      {
        if (it->isValid() && *it != BWAPI::UnitTypes::None && *it != BWAPI::UnitTypes::Unknown &&
            !it->isBuilding())
          b.allCount[it->getID()] += it->isTwoUnitsInOneEgg() ? 2 : 1;
      }
    }
    // Count Zerg morphing units (Egg, Lurker Egg, Guardian/Devourer Cocoon) and morphing buildings
    // (Hatchery->Lair, Lair->Hive, Creep Colony->Sunken/Spore, Spire->Greater Spire).
    if (t == BWAPI::UnitTypes::Zerg_Egg || t == BWAPI::UnitTypes::Zerg_Lurker_Egg ||
        t == BWAPI::UnitTypes::Zerg_Cocoon || (t.isBuilding() && u->isMorphing()))
    {
      const BWAPI::UnitType bt = u->getBuildType();
      if (bt.isValid() && bt != BWAPI::UnitTypes::None && bt != BWAPI::UnitTypes::Unknown)
        b.allCount[bt.getID()] += bt.isTwoUnitsInOneEgg() ? 2 : 1;
    }

    const BWAPI::TechType rtech = u->getTech();
    if (rtech != BWAPI::TechTypes::None && rtech != BWAPI::TechTypes::Unknown) b.researchingTechs.insert(rtech.getID());
    const BWAPI::UpgradeType rupg = u->getUpgrade();
    if (rupg != BWAPI::UpgradeTypes::None && rupg != BWAPI::UpgradeTypes::Unknown) b.upgradingUpgrades.insert(rupg.getID());

    if (t.isWorker())
    {
      if (u->isGatheringGas() || u->isCarryingGas()) ++gasWorkers;
      else if (u->isGatheringMinerals() || u->isCarryingMinerals()) ++mineralWorkers;
      if (u->isIdle() && !u->isConstructing()) ++idleWorkers;
    }

    // Keep individually controlled aircraft and drop crews out of squad orders.
    if (isCombatType(t) && t != BWAPI::UnitTypes::Protoss_Shuttle &&
        t != BWAPI::UnitTypes::Protoss_Reaver && t != BWAPI::UnitTypes::Protoss_Arbiter &&
        t != BWAPI::UnitTypes::Protoss_Observer && t != BWAPI::UnitTypes::Protoss_Corsair && u->isCompleted())
    {
      b.combatUnits.push_back(u);
      const BWAPI::Position p = u->getPosition();
      sx += static_cast<double>(p.x);
      sy += static_cast<double>(p.y);
    }

    if (t.isResourceDepot()) b.ownDepotPos.push_back(u->getPosition());

    const int id = u->getID();
    const int hp = u->getHitPoints() + u->getShields();
    const std::map<int, int>::iterator it = lastHp_.find(id);
    if (it != lastHp_.end() && hp < it->second)
    {
      b.lastDamagedAny = b.seconds;
      if (t.isBuilding() || t == BWAPI::UnitTypes::Protoss_Probe)
      {
        const BWAPI::Position dp = u->getPosition();
        if (dp.isValid()) damagedHomeAssets.push_back(dp);
      }
    }
    hpNow[id] = hp;
  }

  // Ignore damage to forward structures and scouts far from our depots.
  for (size_t i = 0; i < damagedHomeAssets.size(); ++i)
  {
    const BWAPI::Position& dp = damagedHomeAssets[i];
    bool nearOwnBase = false;
    if (!b.ownDepotPos.empty())
    {
      for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
      {
        if (dp.getDistance(b.ownDepotPos[k]) <= 20.0 * 32.0) { nearOwnBase = true; break; }
      }
    }
    else if (b.selfBase.isValid())
    {
      const BWAPI::Position selfPos(b.selfBase.x * 32 + 64, b.selfBase.y * 32 + 48);
      if (dp.getDistance(selfPos) <= 20.0 * 32.0) nearOwnBase = true;
    }
    if (nearOwnBase)
    {
      b.lastDamagedSelf = b.seconds;
      b.lastDamagedSelfPos = dp;
      b.lastDamagedSelfPosValid = true;
      break;
    }
  }

  b.mineralWorkers = mineralWorkers;
  b.gasWorkers = gasWorkers;
  b.idleWorkers = idleWorkers;
  b.workers = b.countAll(self->getRace().getWorker());

  // Compute saturation target around all own completed depots:
  //   2 workers per live mineral patch + 3 workers per geyser/refinery (capped at 66).
  //   Also track per-depot worker counts for operationalBasesAtLeast.
  {
    std::vector<BWAPI::TilePosition> realCompletedDepots;
    std::vector<BWAPI::TilePosition> completedDepots;
    for (auto& u : self->getUnits())
    {
      if (u && u->exists() && u->getType().isResourceDepot() && u->isCompleted())
      {
        realCompletedDepots.push_back(u->getTilePosition());
        completedDepots.push_back(u->getTilePosition());
      }
    }
    b.baseWorkerCounts.assign(realCompletedDepots.size(), 0);
    if (!realCompletedDepots.empty())
    {
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
        const BWAPI::TilePosition wt = u->getTilePosition();
        if (!wt.isValid()) continue;
        const int wl = BWAPI::Broodwar->getGroundHeight(wt.x, wt.y) / 2;
        int bestIdx = -1;
        double bestDist = 14.0001;
        for (size_t i = 0; i < realCompletedDepots.size(); ++i)
        {
          const BWAPI::TilePosition& dp = realCompletedDepots[i];
          const int dl = BWAPI::Broodwar->getGroundHeight(dp.x + 1, dp.y + 1) / 2;
          if (dl != wl) continue;
          const double d = tileDist(wt, dp);
          if (d < bestDist)
          {
            bestDist = d;
            bestIdx = static_cast<int>(i);
          }
        }
        if (bestIdx >= 0) b.baseWorkerCounts[static_cast<size_t>(bestIdx)] += 1;
      }
    }
    if (completedDepots.empty() && b.selfBase.isValid()) completedDepots.push_back(b.selfBase);

    int localMin = 0;
    std::vector<int> depotMinPatches(completedDepots.size(), 0);
    const BWAPI::Unitset& visMin = BWAPI::Broodwar->getMinerals();
    for (auto& m : visMin)
    {
      if (!m || !m->exists() || m->getResources() <= 0) continue;
      const BWAPI::TilePosition mt = m->getTilePosition();
      if (!mt.isValid()) continue;
      for (size_t i = 0; i < completedDepots.size(); ++i)
      {
        if (tileDist(mt, completedDepots[i]) <= 10.5 && isSameElevationLineClear(completedDepots[i], mt, 2, 1))
        {
          ++localMin;
          ++depotMinPatches[i];
          break;
        }
      }
    }

    std::vector<BWAPI::TilePosition> countedGeysers;
    const int mw = BWAPI::Broodwar->mapWidth();
    const int mh = BWAPI::Broodwar->mapHeight();
    auto geyserMatchesDepot = [&](const BWAPI::TilePosition& gt, const BWAPI::TilePosition& dt) -> bool
    {
      if (tileDist(gt, dt) > 15.5) return false;
      const int dl = BWAPI::Broodwar->getGroundHeight(dt.x + 1, dt.y + 1) / 2;
      const int gl0 = BWAPI::Broodwar->getGroundHeight(gt.x, gt.y) / 2;
      const int cx = std::min(mw - 1, gt.x + 2);
      const int cy = std::min(mh - 1, gt.y + 1);
      const int glc = BWAPI::Broodwar->getGroundHeight(cx, cy) / 2;
      return (gl0 == dl || glc == dl);
    };
    const BWAPI::Unitset& staticGeysers = BWAPI::Broodwar->getStaticGeysers();
    for (auto& g : staticGeysers)
    {
      if (!g) continue;
      const BWAPI::TilePosition gt = (g->exists() && g->getTilePosition().isValid())
        ? g->getTilePosition() : g->getInitialTilePosition();
      if (!gt.isValid()) continue;
      bool nearDepot = false;
      for (size_t i = 0; i < completedDepots.size(); ++i)
      {
        if (geyserMatchesDepot(gt, completedDepots[i])) { nearDepot = true; break; }
      }
      if (!nearDepot) continue;
      bool dup = false;
      for (size_t i = 0; i < countedGeysers.size(); ++i)
        if (tileDist(gt, countedGeysers[i]) < 2.0) { dup = true; break; }
      if (!dup) countedGeysers.push_back(gt);
    }
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->getType().isRefinery()) continue;
      const BWAPI::TilePosition gt = u->getTilePosition();
      if (!gt.isValid()) continue;
      bool nearDepot = false;
      for (size_t i = 0; i < completedDepots.size(); ++i)
      {
        if (geyserMatchesDepot(gt, completedDepots[i])) { nearDepot = true; break; }
      }
      if (!nearDepot) continue;
      bool dup = false;
      for (size_t i = 0; i < countedGeysers.size(); ++i)
        if (tileDist(gt, countedGeysers[i]) < 2.0) { dup = true; break; }
      if (!dup) countedGeysers.push_back(gt);
    }

    int inProgressDepots = 0;
    int ownedRefineries = 0;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType().isResourceDepot() && !u->isCompleted()) ++inProgressDepots;
      if (u->getType().isRefinery()) ++ownedRefineries;
    }
    int pendingRefineries = 0;
    for (size_t i = 0; i < pendingBuilds_.size(); ++i)
    {
      if (!pendingBuilds_[i].type.isValid()) continue;
      if (pendingBuilds_[i].type.isResourceDepot()) ++inProgressDepots;
      if (pendingBuilds_[i].type.isRefinery()) ++pendingRefineries;
    }

    b.localMineralPatches = localMin;
    b.localGeysers = static_cast<int>(countedGeysers.size());
    if (self->getRace() == BWAPI::Races::Terran)
    {
      struct MinSiteRank { bool isMain; double distMain; int patches; };
      std::vector<MinSiteRank> minSites;
      for (size_t i = 0; i < completedDepots.size(); ++i)
      {
        if (depotMinPatches[i] < 4) continue;
        const bool isMain = b.selfBase.isValid() && tileDist(completedDepots[i], b.selfBase) <= 4.0;
        const double dm = b.selfBase.isValid() ? tileDist(completedDepots[i], b.selfBase) : 0.0;
        minSites.push_back(MinSiteRank{ isMain, dm, depotMinPatches[i] });
      }
      if (minSites.empty())
      {
        for (size_t i = 0; i < completedDepots.size(); ++i)
        {
          const bool isMain = b.selfBase.isValid() && tileDist(completedDepots[i], b.selfBase) <= 4.0;
          const double dm = b.selfBase.isValid() ? tileDist(completedDepots[i], b.selfBase) : 0.0;
          minSites.push_back(MinSiteRank{ isMain, dm, depotMinPatches[i] });
        }
      }
      std::sort(minSites.begin(), minSites.end(), [](const MinSiteRank& a, const MinSiteRank& c)
      {
        if (a.isMain != c.isMain) return a.isMain;
        return a.distMain < c.distMain;
      });
      int mineralWant = 0;
      const size_t capBases = (std::min)(minSites.size(), static_cast<size_t>(4));
      for (size_t i = 0; i < capBases; ++i)
      {
        mineralWant += (std::min)(minSites[i].patches * 2, minSites[i].isMain ? 20 : 16);
      }
      const int extraInProg = (capBases < 4) ? inProgressDepots * 8 : 0;
      mineralWant = (std::min)(mineralWant + extraInProg, 52);
      int gasWant = 0;
      int countedRef = 0;
      const int maxRefs = (std::min)(b.localGeysers, 8);
      auto refIsMain = [&](const BWAPI::TilePosition& rtTile) -> bool
      {
        return b.selfBase.isValid() && geyserMatchesDepot(rtTile, b.selfBase);
      };
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isRefinery()) continue;
        if (countedRef >= maxRefs) break;
        gasWant += refIsMain(u->getTilePosition()) ? 4 : 3;
        ++countedRef;
      }
      for (size_t i = 0; i < pendingBuilds_.size() && countedRef < maxRefs; ++i)
      {
        if (!pendingBuilds_[i].type.isRefinery()) continue;
        gasWant += refIsMain(pendingBuilds_[i].tile) ? 4 : 3;
        ++countedRef;
      }
      b.optimalWorkers = (std::min)(62, mineralWant + gasWant);
    }
    else
    {
      // Cap mineral-mining workers at 26 (13 mineral patches * 2) so workers do not eat into
      // army supply; gas slots scale only with built/pending refineries (capped at 8).
      const int mineralWorkerCap = 26;
      const int rawMineralWant = b.localMineralPatches * 2 + inProgressDepots * 10;
      const int mineralWant = (std::min)(rawMineralWant, mineralWorkerCap);
      const int activeRefSlots = (std::min)(ownedRefineries + pendingRefineries,
                                            (std::min)(b.localGeysers, 8));
      const int gasWant = activeRefSlots * 3;
      int opt = mineralWant + gasWant;
      if (opt > 50) opt = 50;
      b.optimalWorkers = opt;
    }
  }

  if (!b.combatUnits.empty())
  {
    double fx = 0.0, fy = 0.0;
    int fn = 0;
    if (!strikeSquadIds_.empty())
    {
      for (size_t i = 0; i < b.combatUnits.size(); ++i)
      {
        BWAPI::Unit u = b.combatUnits[i];
        if (strikeSquadIds_.find(u->getID()) != strikeSquadIds_.end())
        {
          const BWAPI::Position p = u->getPosition();
          fx += static_cast<double>(p.x);
          fy += static_cast<double>(p.y);
          ++fn;
        }
      }
    }
    if (fn >= 3)
    {
      b.armyCenter = BWAPI::Position(static_cast<int>(fx / static_cast<double>(fn)),
                                     static_cast<int>(fy / static_cast<double>(fn)));
    }
    else
    {
      b.armyCenter = BWAPI::Position(static_cast<int>(sx / static_cast<double>(b.combatUnits.size())),
                                     static_cast<int>(sy / static_cast<double>(b.combatUnits.size())));
    }
    b.armyCenterValid = b.armyCenter.isValid();
  }

  double army = 0.0;
  for (size_t i = 0; i < b.combatUnits.size(); ++i)
    army += static_cast<double>(b.combatUnits[i]->getType().supplyRequired()) * 0.5;
  b.armySupply = army;

  // completed techs / upgrades (bounded id ranges)
  for (int i = 0; i < BWAPI::TechTypes::Enum::MAX; ++i)
  {
    const BWAPI::TechType tt(i);
    if (tt == BWAPI::TechTypes::None || tt == BWAPI::TechTypes::Unknown) continue;
    if (tt.getName().empty()) continue;
    if (self->hasResearched(tt)) b.techDone.insert(i);
  }
  for (int i = 0; i < BWAPI::UpgradeTypes::Enum::MAX; ++i)
  {
    const BWAPI::UpgradeType uu(i);
    if (uu == BWAPI::UpgradeTypes::None || uu == BWAPI::UpgradeTypes::Unknown) continue;
    const int ulvl = self->getUpgradeLevel(uu);
    if (ulvl > 0)
    {
      b.upgradeDone.insert(i);
      b.upgradeLevel[i] = ulvl;
    }
  }

  // ---- ally ----
  b.allyExists = false;
  b.allyPosValid = false;
  b.allyBase = BWAPI::TilePositions::None;
  b.allyDepotPos.clear();
  for (BWAPI::Player p : BWAPI::Broodwar->allies())
  {
    if (!p || p->isObserver() || p->isDefeated()) continue;
    b.allyExists = true;
    b.allyBase = p->getStartLocation();

    double asx = 0.0, asy = 0.0;
    int an = 0;
    std::vector<BWAPI::Unit> damagedAllyBldgs;
    for (auto& u : p->getUnits())
    {
      if (!u || !u->exists()) continue;
      const BWAPI::UnitType t = u->getType();
      if (t.isResourceDepot()) b.allyDepotPos.push_back(u->getPosition());
      const int id = u->getID();
      const int hp = u->getHitPoints() + u->getShields();
      const std::map<int, int>::iterator it = lastHp_.find(id);
      if (it != lastHp_.end() && hp < it->second)
      {
        b.lastDamagedAny = b.seconds;
        if (t.isBuilding()) damagedAllyBldgs.push_back(u);
      }
      hpNow[id] = hp;
      if (isCombatType(t) && u->isCompleted())
      {
        const BWAPI::Position pos = u->getPosition();
        asx += static_cast<double>(pos.x);
        asy += static_cast<double>(pos.y);
        ++an;
      }
    }
    for (size_t i = 0; i < damagedAllyBldgs.size(); ++i)
    {
      BWAPI::Unit au = damagedAllyBldgs[i];
      const BWAPI::Position dp = au->getPosition();
      if (!dp.isValid()) continue;
      bool nearAllyBase = false;
      if (!b.allyDepotPos.empty())
      {
        for (size_t k = 0; k < b.allyDepotPos.size(); ++k)
        {
          if (dp.getDistance(b.allyDepotPos[k]) <= 22.0 * 32.0) { nearAllyBase = true; break; }
        }
      }
      else if (b.allyBase.isValid())
      {
        const BWAPI::Position allyPos(b.allyBase.x * 32 + 64, b.allyBase.y * 32 + 48);
        if (dp.getDistance(allyPos) <= 22.0 * 32.0) nearAllyBase = true;
      }
      if (!nearAllyBase) continue;
      bool realEnemyAttack = au->isUnderAttack();
      if (!realEnemyAttack)
      {
        const BWAPI::Unitset nearby = BWAPI::Broodwar->getUnitsInRadius(dp, 16 * 32);
        for (auto& eu : nearby)
        {
          if (eu && eu->exists() && self->isEnemy(eu->getPlayer()))
          {
            realEnemyAttack = true;
            break;
          }
        }
      }
      if (realEnemyAttack)
      {
        b.lastDamagedAlly = b.seconds;
        b.lastDamagedAllyPos = dp;
        b.lastDamagedAllyPosValid = true;
        break;
      }
    }
    if (an > 0)
    {
      b.allyPos = BWAPI::Position(static_cast<int>(asx / an), static_cast<int>(asy / an));
      b.allyPosValid = b.allyPos.isValid();
    }
    break;  // only the first ally is tracked
  }
  lastHp_.swap(hpNow);

  if (b.allyExists && !b.allyPosValid && b.allyBase.isValid())
  {
    BWAPI::Position p(b.allyBase);
    p.x += 64;
    p.y += 48;
    if (p.isValid())
    {
      b.allyPos = p;
      b.allyPosValid = true;
    }
  }

  // ---- visible enemies ----
  double enemySupply = 0.0;
  double enemyAirSupply = 0.0;
  int mutalisks = 0;
  for (BWAPI::Player e : BWAPI::Broodwar->enemies())
  {
    if (!e || e->isDefeated()) continue;
    const BWAPI::Race er = e->getRace();
    if (er == BWAPI::Races::Terran) b.enemyHasTerran = true;
    else if (er == BWAPI::Races::Protoss) b.enemyHasProtoss = true;
    else if (er == BWAPI::Races::Zerg) b.enemyHasZerg = true;
    for (auto& u : e->getUnits())
    {
      if (!u || !u->exists()) continue;
      const BWAPI::UnitType t = u->getType();
      if (t.isBeacon() || t.isSpecialBuilding()) continue;
      const BWAPI::Race ur = t.getRace();
      if (ur == BWAPI::Races::Terran) b.enemyHasTerran = true;
      else if (ur == BWAPI::Races::Protoss) b.enemyHasProtoss = true;
      else if (ur == BWAPI::Races::Zerg) b.enemyHasZerg = true;
      b.visibleEnemyPos.push_back(u->getPosition());
      if (!enemyBaseConfirmed_ && t.isBuilding())
      {
        const BWAPI::TilePosition bt = u->getTilePosition();
        if (bt.isValid())
        {
          const BWAPI::TilePosition ownStart = self->getStartLocation();
          BWAPI::TilePosition matched = bt;
          double bestD = 18.0;
          const BWAPI::TilePosition::list& starts = BWAPI::Broodwar->getStartLocations();
          for (BWAPI::TilePosition::list::const_iterator sit = starts.begin(); sit != starts.end(); ++sit)
          {
            const BWAPI::TilePosition& stp = *sit;
            if (!stp.isValid()) continue;
            if (ownStart.isValid() && tileDist(stp, ownStart) < 12.0) continue;
            if (b.allyExists && b.allyBase.isValid() && tileDist(stp, b.allyBase) < 12.0) continue;
            const double d = tileDist(stp, bt);
            if (d <= bestD)
            {
              bestD = d;
              matched = stp;
            }
          }
          confirmedEnemyBase_ = matched;
          enemyBaseConfirmed_ = true;
          logLine("scout: enemy base confirmed at (" + std::to_string(matched.x) + "," + std::to_string(matched.y) + ")");
        }
      }
      if (isCombatType(t)) enemySupply += static_cast<double>(t.supplyRequired()) * 0.5;
      if (isAirThreatType(t)) enemyAirSupply += static_cast<double>(t.supplyRequired()) * 0.5;
      if (t == BWAPI::UnitTypes::Zerg_Mutalisk) ++mutalisks;
      if (t == BWAPI::UnitTypes::Protoss_Carrier ||
          t == BWAPI::UnitTypes::Protoss_Arbiter ||
          t == BWAPI::UnitTypes::Protoss_Reaver ||
          t == BWAPI::UnitTypes::Protoss_Shuttle ||
          t == BWAPI::UnitTypes::Terran_Battlecruiser ||
          t == BWAPI::UnitTypes::Terran_Science_Vessel ||
          t == BWAPI::UnitTypes::Terran_Dropship)
      {
        b.enemyHasCapitalMech = true;
      }
      if (t == BWAPI::UnitTypes::Terran_Battlecruiser)
      {
        enemyBcSeenFrame_[u->getID()] = b.frame;
        enemyHeavyAirSeenFrame_[u->getID()] = b.frame;
      }
      else if (t == BWAPI::UnitTypes::Protoss_Carrier)
      {
        enemyHeavyAirSeenFrame_[u->getID()] = b.frame;
      }
    }
  }
  for (std::map<int, int>::iterator it = enemyBcSeenFrame_.begin(); it != enemyBcSeenFrame_.end(); )
  {
    if (b.frame - it->second > 4320) it = enemyBcSeenFrame_.erase(it);
    else ++it;
  }
  for (std::map<int, int>::iterator it = enemyHeavyAirSeenFrame_.begin(); it != enemyHeavyAirSeenFrame_.end(); )
  {
    if (b.frame - it->second > 4320) it = enemyHeavyAirSeenFrame_.erase(it);
    else ++it;
  }
  b.enemyArmySupplyVisible = enemySupply;
  b.enemyAirSupplyVisible = enemyAirSupply;
  // Keep the response while a raid slips back into fog of war.
  if (b.frame - b.lastMutaliskFrame > 90 * 24) b.recentMutalisks = 0;
  if (mutalisks)
  {
    b.lastMutaliskFrame = b.frame;
    b.recentMutalisks = std::max(mutalisks, b.recentMutalisks);
  }
  if (enemyAirSupply > b.enemyAirSupplyPeak) b.enemyAirSupplyPeak = enemyAirSupply;

  // ---- base positions ----
  b.selfBase = self->getStartLocation();
  if (!b.selfBase.isValid())
  {
    for (auto& u : self->getUnits())
    {
      if (u && u->exists() && u->getType().isResourceDepot())
      {
        b.selfBase = u->getTilePosition();
        break;
      }
    }
  }

  b.enemyBase = BWAPI::TilePositions::None;
  if (enemyBaseConfirmed_ && confirmedEnemyBase_.isValid())
  {
    b.enemyBase = confirmedEnemyBase_;
  }
  else if (BWAPI::Player enemy = BWAPI::Broodwar->enemy())
  {
    const BWAPI::TilePosition tp = enemy->getStartLocation();
    if (tp.isValid()) b.enemyBase = tp;
  }
  if (!b.enemyBase.isValid() && b.selfBase.isValid())
  {
    double best = 1e18;
    const BWAPI::TilePosition::list& starts = BWAPI::Broodwar->getStartLocations();
    for (BWAPI::TilePosition::list::const_iterator it = starts.begin(); it != starts.end(); ++it)
    {
      const BWAPI::TilePosition& tp = *it;
      if (!tp.isValid()) continue;
      if (tileDist(tp, b.selfBase) < 12.0) continue;
      if (b.allyExists && b.allyBase.isValid() && tileDist(tp, b.allyBase) < 12.0) continue;
      const double d = tileDist(tp, b.selfBase);
      if (d < best) { best = d; b.enemyBase = tp; }
    }
  }

  // ---- static map data (sampled once per game) ----
  if (b.allStartLocations.empty())
  {
    const BWAPI::TilePosition::list& starts = BWAPI::Broodwar->getStartLocations();
    for (BWAPI::TilePosition::list::const_iterator it = starts.begin(); it != starts.end(); ++it)
    {
      if (it->isValid()) b.allStartLocations.push_back(*it);
    }
  }
  if (b.mineralSpots.empty())
  {
    const BWAPI::Unitset& mins = BWAPI::Broodwar->getStaticMinerals();
    for (auto& m : mins)
    {
      if (!m) continue;
      PlayerState::MineralSpot sp;
      sp.tile = m->exists() && m->getTilePosition().isValid() ? m->getTilePosition() : m->getInitialTilePosition();
      if (!sp.tile.isValid()) continue;
      sp.pos = m->exists() && m->getPosition().isValid() ? m->getPosition() : tileCenterPos(sp.tile, 2, 1);
      b.mineralSpots.push_back(sp);
    }
  }

  // ---- reconcile pending (dispatched but not yet started) construction orders ----
  for (size_t i = 0; i < pendingBuilds_.size(); )
  {
    const PendingBuild& pb = pendingBuilds_[i];
    bool started = false;
    // 1) a structure of the reserved type is now under construction near the tile -> started.
    //    (Ignore already-completed buildings of the same type: a neighbouring finished building
    //    must not swallow a fresh reservation before its worker arrives.)
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getType() != pb.type) continue;
      if (u->isCompleted()) continue;
      // Exact tile match: flush-clustered sibling buildings (Barracks 4x3 / Depot 3x2) sit
      // within 2..3 tiles of each other, so a <= 3.0 radius swallowed the fresh reservation!
      if (u->getTilePosition() == pb.tile) { started = true; break; }
    }
    bool canceled = false;
    const char* cancelReason = "";
    // 2) worker died, became idle (order canceled / spot occupied), or timed out
    if (!started)
    {
      BWAPI::Unit w = nullptr;
      for (auto& u : self->getUnits())
      {
        if (u && u->exists() && u->getID() == pb.workerId) { w = u; break; }
      }
      const int elapsed = b.frame - pb.startFrame;
      const int latencyGrace = BWAPI::Broodwar->getLatencyFrames() + 4;
      const int graceFrames = latencyGrace > 12 ? latencyGrace : 12;
      if (!w)
      {
        canceled = true;
        cancelReason = "worker_dead";
      }
      else if (elapsed > 24 * 60)
      {
        canceled = true;  // 60s timeout
        cancelReason = "timeout";
      }
      else if (elapsed > graceFrames)
      {
        if (w->isConstructing())
        {
          // BWAPI's isConstructing() is true while moving to construct AND while constructing.
          // Only treat as canceled if the worker switched to another building type or site.
          const BWAPI::UnitType bt = w->getBuildType();
          const BWAPI::Unit bu = w->getBuildUnit();
          if (bt != BWAPI::UnitTypes::None && bt != BWAPI::UnitTypes::Unknown && bt != pb.type)
          {
            canceled = true;
            cancelReason = "switched_build";
          }
          else if (bu && bu->exists() && bu->getTilePosition() != pb.tile)
          {
            canceled = true;
            cancelReason = "switched_build";
          }
        }
        else if (w->isIdle() || w->isGatheringMinerals() || w->isGatheringGas() ||
                 w->isCarryingMinerals() || w->isCarryingGas())
        {
          // Past command latency and no longer constructing: the build order was canceled/dropped.
          canceled = true;
          cancelReason = "order_dropped";
        }
      }
    }
    if (!started && !canceled && footprintHasCreep(pb.tile, pb.type))
    {
      canceled = true;
      cancelReason = "creep_detected";
    }
    if (started || canceled)
    {
      if (canceled)
      {
        const bool creepFail = (std::string(cancelReason) == "creep_detected") ||
                               footprintHasCreep(pb.tile, pb.type);
        const int blacklistFrames = creepFail ? (24 * 60) : 240;
        // Failed to start (e.g. creep or spot got occupied): blacklist & cool down.
        blockBuildAttempt(pb.label, pb.tile, b.frame, blacklistFrames);
        if (creepFail) invalidateExpansionSites(b.frame);
        if (pb.tile.isValid())
          logLine("exec: construction of " + pb.type.getName() + " at (" +
                  std::to_string(pb.tile.x) + "," + std::to_string(pb.tile.y) +
                  ") was canceled (" + cancelReason +
                  ", bank=" + std::to_string(b.minerals) + "m/" + std::to_string(b.gas) + "g" +
                  " need=" + std::to_string(pb.type.mineralPrice()) + "m/" + std::to_string(pb.type.gasPrice()) + "g" +
                  "), tile blacklisted for " + (creepFail ? "60s (creep)" : "10s"));
      }
      pendingBuilds_.erase(pendingBuilds_.begin() + static_cast<std::ptrdiff_t>(i));
    }
    else ++i;
  }

  if (expandBuilderId_ >= 0)
  {
    BWAPI::Unit eb = BWAPI::Broodwar->getUnit(expandBuilderId_);
    bool releaseExpand = (!eb || !eb->exists() || !eb->getType().isWorker()) ||
                         (b.frame > expandBuilderUntilFrame_) ||
                         (eb->isUnderAttack() && eb->getHitPoints() < 35);
    if (!releaseExpand && expandBuilderTile_.isValid())
    {
      const BWAPI::UnitType depotType = self->getRace().getResourceDepot();
      for (auto& u : self->getUnits())
      {
        if (u && u->exists() && u->getType().isResourceDepot() &&
            tileDist(u->getTilePosition(), expandBuilderTile_) <= 3.0)
        {
          releaseExpand = true;
          break;
        }
      }
      if (!releaseExpand && footprintHasCreep(expandBuilderTile_, depotType))
      {
        blockBuildAttempt("expand", expandBuilderTile_, b.frame, 24 * 60);
        invalidateExpansionSites(b.frame);
        releaseExpand = true;
      }
      if (!releaseExpand)
      {
        for (BWAPI::Player p : BWAPI::Broodwar->getPlayers())
        {
          if (!p || p == self || p->isNeutral()) continue;
          for (auto& u : p->getUnits())
          {
            if (u && u->exists() && u->getType().isBuilding() &&
                tileDist(u->getTilePosition(), expandBuilderTile_) <= 6.0)
            {
              releaseExpand = true;
              break;
            }
          }
          if (releaseExpand) break;
        }
      }
    }
    if (releaseExpand)
    {
      expandBuilderId_ = -1;
      expandBuilderTile_ = BWAPI::TilePositions::None;
      expandBuilderUntilFrame_ = 0;
    }
  }

  // ---- threat level ----
  // A Protoss screen can warn the base before the first shots land. Ignore
  // harmless scouts, and keep the alert through brief breaks in vision.
  bool enemyNearSelfBase = false;
  for (BWAPI::Player e : BWAPI::Broodwar->enemies())
  {
    if (!e || e->isDefeated() || enemyNearSelfBase) continue;
    for (auto& eu : e->getUnits())
    {
      if (!eu || !eu->exists()) continue;
      const BWAPI::UnitType et = eu->getType();
      if (et.isWorker() || et == BWAPI::UnitTypes::Zerg_Overlord ||
          et == BWAPI::UnitTypes::Protoss_Observer ||
          et.isBeacon() || et.isSpecialBuilding())
        continue;
      if (et.isBuilding() && !et.canAttack() && et != BWAPI::UnitTypes::Terran_Bunker)
        continue;
      const bool isRealThreat =
          et.canAttack() ||
          et == BWAPI::UnitTypes::Terran_Bunker ||
          et == BWAPI::UnitTypes::Protoss_Reaver ||
          et == BWAPI::UnitTypes::Protoss_High_Templar ||
          et == BWAPI::UnitTypes::Protoss_Shuttle ||
          et == BWAPI::UnitTypes::Terran_Dropship ||
          et == BWAPI::UnitTypes::Zerg_Lurker ||
          et == BWAPI::UnitTypes::Zerg_Defiler;
      if (!isRealThreat) continue;
      // A distant enemy turret can't raid the mineral line. Let Corsairs
      // intercept air-only threats without pulling the ground force back.
      if (protoss && et.canAttack() && et.groundWeapon() == BWAPI::WeaponTypes::None &&
          et != BWAPI::UnitTypes::Protoss_Carrier && et != BWAPI::UnitTypes::Protoss_Reaver &&
          et != BWAPI::UnitTypes::Terran_Bunker) continue;
      const int warningRadius = (protoss ? (et.isBuilding() ? 10 : 22) : 18) * 32;
      const BWAPI::Position ep = eu->getPosition();
      if (!ep.isValid()) continue;
      if (!b.ownDepotPos.empty())
      {
        for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
        {
          const BWAPI::Position& dp = b.ownDepotPos[k];
          if (ep.getDistance(dp) <= warningRadius)
          {
            if (!eu->isFlying() && ep.getDistance(dp) > 10.0 * 32.0 && !groundRoute_.direct(dp, ep))
              continue;
            enemyNearSelfBase = true;
            break;
          }
        }
      }
      else if (b.selfBase.isValid())
      {
        const BWAPI::Position selfPos(b.selfBase.x * 32 + 64, b.selfBase.y * 32 + 48);
        if (ep.getDistance(selfPos) <= warningRadius &&
            (eu->isFlying() || ep.getDistance(selfPos) <= 10.0 * 32.0 || groundRoute_.direct(selfPos, ep)))
          enemyNearSelfBase = true;
      }
      if (enemyNearSelfBase)
      {
        if (protoss) b.homeAlertPos = ep;
        break;
      }
    }
  }
  int tl = 0;
  if (protoss && (enemyNearSelfBase || b.lastDamagedSelf == b.seconds))
  {
    if (b.lastDamagedSelf == b.seconds) b.homeAlertPos = b.lastDamagedSelfPos;
    b.homeAlertUntil = b.frame + 10 * 24;
  }
  if (b.seconds - b.lastDamagedSelf <= 6.0 || enemyNearSelfBase || b.frame < b.homeAlertUntil) tl = 3;
  else if (b.seconds - b.lastDamagedAlly <= 6.0 || b.seconds - b.lastDamagedAny <= 3.0) tl = 2;
  else if (!b.visibleEnemyPos.empty()) tl = 1;
  b.threatLevel = tl;

  // ---- expansion candidate sites (cached ~7s) ----
  refreshExpansionSites();

  // ---- resolve any Random/Unknown participant races once scouted ----
  updateParticipantRaces();

  // ---- Terran 200-supply dynamic doctrine & tactical plugin flags ----
  if (self->getRace() == BWAPI::Races::Terran)
  {
    const int basesDone = b.countDone(BWAPI::UnitTypes::Terran_Command_Center);
    std::string nextDoc = "mech";
    if ((b.seconds >= 780.0 && basesDone >= 3 && b.gas >= 800 &&
         b.countAll(BWAPI::UnitTypes::Terran_Starport) >= 1) ||
        (b.seconds >= 720.0 && basesDone >= 3 && b.gas >= 600 && b.enemyAirSupplyPeak >= 12.0))
    {
      nextDoc = "bc_fleet";
    }
    else if (basesDone >= 3 && b.minerals >= 2200 && b.gas < 450)
    {
      nextDoc = "steel_flood";
    }
    else if (b.enemyHasZerg && !b.enemyHasProtoss && !b.enemyHasTerran &&
             b.seconds >= 300.0 && b.gas < 160 && b.minerals >= 800)
    {
      nextDoc = "bio_swarm";
    }
    else if (terranDoctrine_ == "bc_fleet" && b.gas >= 300 &&
             (b.countAll(BWAPI::UnitTypes::Terran_Battlecruiser) >= 1 ||
              b.countAll(BWAPI::UnitTypes::Terran_Physics_Lab) >= 1))
    {
      nextDoc = "bc_fleet";
    }
    if (nextDoc != terranDoctrine_ &&
        ((b.frame - lastDoctrineSwitchFrame_ >= 2160) ||
         (lastDoctrineSwitchFrame_ < 0 && b.seconds >= 420.0)))
    {
      terranDoctrine_ = nextDoc;
      lastDoctrineSwitchFrame_ = b.frame;
      logLine("doctrine -> " + terranDoctrine_);
    }
    const bool nukeActive = (nukeEasterEggRolled_ && basesDone >= 4 && b.seconds >= 660.0) ||
                            (b.seconds >= 1080.0 && basesDone >= 4 && b.minerals >= 1500 && b.gas >= 500);
    b.vars["doctrine"] = Json(terranDoctrine_);
    b.vars["enemyCapitalMech"] = Json(b.enemyHasCapitalMech ? 1.0 : 0.0);
    b.vars["nukeMode"] = Json(nukeActive ? 1.0 : 0.0);
    const int recentBc = static_cast<int>(enemyBcSeenFrame_.size());
    const int recentHeavyAir = static_cast<int>(enemyHeavyAirSeenFrame_.size());
    const bool bcHeavy = (recentBc >= 3) || (recentBc >= 2 && b.enemyAirSupplyPeak >= 18.0);
    const bool heavyAir = bcHeavy || (recentHeavyAir >= 3) || (recentHeavyAir >= 2 && b.enemyAirSupplyPeak >= 18.0);
    b.vars["enemyBcHeavy"] = Json(bcHeavy ? 1.0 : 0.0);
    b.vars["enemyHeavyAir"] = Json(heavyAir ? 1.0 : 0.0);
    if (heavyAir)
    {
      logOnce("alert:heavyAir", "alert: heavy enemy capital air detected (bc=" + std::to_string(recentBc) +
                                ", heavyAir=" + std::to_string(recentHeavyAir) + ")");
    }

    if (b.enemyHasTerran)
    {
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et.getRace() != BWAPI::Races::Terran) continue;
          if (et == BWAPI::UnitTypes::Terran_Marine ||
              et == BWAPI::UnitTypes::Terran_Medic ||
              et == BWAPI::UnitTypes::Terran_Firebat ||
              et == BWAPI::UnitTypes::Terran_Vulture ||
              et == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
              et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
              et == BWAPI::UnitTypes::Terran_Goliath ||
              et == BWAPI::UnitTypes::Terran_Wraith ||
              et == BWAPI::UnitTypes::Terran_Dropship ||
              et == BWAPI::UnitTypes::Terran_Science_Vessel ||
              et == BWAPI::UnitTypes::Terran_Battlecruiser ||
              et == BWAPI::UnitTypes::Terran_Barracks ||
              et == BWAPI::UnitTypes::Terran_Academy ||
              et == BWAPI::UnitTypes::Terran_Factory ||
              et == BWAPI::UnitTypes::Terran_Machine_Shop ||
              et == BWAPI::UnitTypes::Terran_Starport)
          {
            seenEnemyTerranUnits_[eu->getID()] = SeenEnemyUnit{ et, b.frame };
          }
        }
      }
      int eBio = 0, eRax = 0, eAcad = 0, eVulture = 0, eTank = 0, eShop = 0, eGoliath = 0, eAir = 0, ePort = 0;
      for (auto it = seenEnemyTerranUnits_.begin(); it != seenEnemyTerranUnits_.end(); )
      {
        if (b.frame - it->second.lastSeenFrame > 24 * 180)
        {
          it = seenEnemyTerranUnits_.erase(it);
          continue;
        }
        const BWAPI::UnitType et = it->second.type;
        if (et == BWAPI::UnitTypes::Terran_Marine ||
            et == BWAPI::UnitTypes::Terran_Medic ||
            et == BWAPI::UnitTypes::Terran_Firebat) ++eBio;
        else if (et == BWAPI::UnitTypes::Terran_Barracks) ++eRax;
        else if (et == BWAPI::UnitTypes::Terran_Academy) ++eAcad;
        else if (et == BWAPI::UnitTypes::Terran_Vulture) ++eVulture;
        else if (et == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
                 et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) ++eTank;
        else if (et == BWAPI::UnitTypes::Terran_Machine_Shop) ++eShop;
        else if (et == BWAPI::UnitTypes::Terran_Goliath) ++eGoliath;
        else if (et == BWAPI::UnitTypes::Terran_Wraith ||
                 et == BWAPI::UnitTypes::Terran_Dropship ||
                 et == BWAPI::UnitTypes::Terran_Battlecruiser ||
                 et == BWAPI::UnitTypes::Terran_Science_Vessel) ++eAir;
        else if (et == BWAPI::UnitTypes::Terran_Starport) ++ePort;
        ++it;
      }
      eBio += (eAcad >= 1 ? 2 : 0) + (eRax > 2 ? (eRax - 2) * 3 : 0);
      eTank += eShop * 2;
      eAir += ePort * 2;

      std::string nextStyle = tvtEnemyStyle_;
      if (eBio >= 6 && eBio >= (eTank + eGoliath) * 2 && (eTank < 4 || eBio >= eTank * 3))
        nextStyle = "bio";
      else if ((eTank + eGoliath >= 5 && eGoliath >= 3 && eVulture <= eGoliath) ||
               (eTank >= 4 && eVulture <= 3) ||
               (eAir >= 3 && eTank >= 2))
        nextStyle = "tank_goliath";
      else if ((eVulture >= 4 && eVulture >= eGoliath + 2) ||
               (eVulture >= 6 && eTank >= 2))
        nextStyle = "vulture_mech";

      if (nextStyle != tvtEnemyStyle_ &&
          (tvtEnemyStyle_ == "standard" || b.frame - lastTvtStyleSwitchFrame_ >= 24 * 30))
      {
        tvtEnemyStyle_ = nextStyle;
        lastTvtStyleSwitchFrame_ = b.frame;
        logLine("tvtStyle -> " + tvtEnemyStyle_ +
                " (bio=" + std::to_string(eBio) +
                " vul=" + std::to_string(eVulture) +
                " tank=" + std::to_string(eTank) +
                " gol=" + std::to_string(eGoliath) +
                " air=" + std::to_string(eAir) + ")");
      }
    }
    b.vars["tvtEnemyStyle"] = Json(tvtEnemyStyle_);
  }
}

// Computes exact 4-connected ground-walking distance (in build tiles) from `origin` once per
// game using shared 4-mini-tile edge walkability checks. Strictly blocks rivers, chasms, and
// cliffs while allowing narrow ramps and bridges.
void Runtime::ensureGroundDistFromMain(const BWAPI::TilePosition& origin)
{
  if (!origin.isValid()) return;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  if (mw <= 0 || mh <= 0) return;
  if (!groundDistFromMain_.empty() && groundDistW_ == mw && groundDistH_ == mh &&
      groundDistOrigin_ == origin)
    return;

  groundDistW_ = mw;
  groundDistH_ = mh;
  groundDistOrigin_ = origin;
  groundDistFromMain_.assign(static_cast<size_t>(mw * mh), -1);

  std::vector<int> queue;
  queue.reserve(static_cast<size_t>(mw * mh));

  // Seed the main base 4x3 footprint + 1-tile border where walkable.
  for (int dy = -1; dy <= 3; ++dy)
  {
    for (int dx = -1; dx <= 4; ++dx)
    {
      const int sx = origin.x + dx;
      const int sy = origin.y + dy;
      if (sx < 0 || sy < 0 || sx >= mw || sy >= mh) continue;
      int wcnt = 0;
      for (int wy = 0; wy < 4; ++wy)
        for (int wx = 0; wx < 4; ++wx)
          if (BWAPI::Broodwar->isWalkable(sx * 4 + wx, sy * 4 + wy)) ++wcnt;
      if (wcnt < 4) continue;
      const int idx = sy * mw + sx;
      if (groundDistFromMain_[idx] == -1)
      {
        groundDistFromMain_[idx] = 0;
        queue.push_back(idx);
      }
    }
  }

  auto canStep = [&](int x, int y, int nx, int ny) -> bool
  {
    if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) return false;
    int pass = 0;
    if (nx == x + 1)
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4 + 3, y * 4 + k) &&
            BWAPI::Broodwar->isWalkable(nx * 4, ny * 4 + k)) ++pass;
    }
    else if (nx == x - 1)
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4, y * 4 + k) &&
            BWAPI::Broodwar->isWalkable(nx * 4 + 3, ny * 4 + k)) ++pass;
    }
    else if (ny == y + 1)
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4 + k, y * 4 + 3) &&
            BWAPI::Broodwar->isWalkable(nx * 4 + k, ny * 4)) ++pass;
    }
    else
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4 + k, y * 4) &&
            BWAPI::Broodwar->isWalkable(nx * 4 + k, ny * 4 + 3)) ++pass;
    }
    return pass >= 2;
  };

  static const int kDx[4] = { 1, -1, 0, 0 };
  static const int kDy[4] = { 0, 0, 1, -1 };
  for (size_t qi = 0; qi < queue.size(); ++qi)
  {
    const int cur = queue[qi];
    const int x = cur % mw;
    const int y = cur / mw;
    const int nd = groundDistFromMain_[cur] + 1;
    for (int d = 0; d < 4; ++d)
    {
      const int nx = x + kDx[d];
      const int ny = y + kDy[d];
      if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) continue;
      const int nidx = ny * mw + nx;
      if (groundDistFromMain_[nidx] != -1) continue;
      if (!canStep(x, y, nx, ny)) continue;
      groundDistFromMain_[nidx] = nd;
      queue.push_back(nidx);
    }
  }
}

int Runtime::groundDistTiles(const BWAPI::TilePosition& tp, int w, int h) const
{
  if (!tp.isValid() || groundDistFromMain_.empty()) return -1;
  int best = -1;
  for (int dy = 0; dy < h; ++dy)
  {
    for (int dx = 0; dx < w; ++dx)
    {
      const int x = tp.x + dx;
      const int y = tp.y + dy;
      if (x < 0 || y < 0 || x >= groundDistW_ || y >= groundDistH_) continue;
      const int d = groundDistFromMain_[static_cast<size_t>(y * groundDistW_ + x)];
      if (d >= 0 && (best < 0 || d < best)) best = d;
    }
  }
  return best;
}

// Recomputes bb_.expansionSites (validated free expansion sites, ranked by shortest safe
// ground-walking path from main base -- never crossing rivers/cliffs into unreachable or
// detour-heavy patches, and avoiding unsafe enemy-side/contested sites).
// Runs at most once every 168 frames (~7s) or when invalidated by Executor after a build attempt.
void Runtime::refreshExpansionSites()
{
  const int kExpandRecheckFrames = 168;
  PlayerState& b = bb_;
  if (expandCacheValid_ && b.frame - expandCacheFrame_ < kExpandRecheckFrames) return;

  expandCacheFrame_ = b.frame;
  expandCacheValid_ = true;
  b.expansionSites.clear();

  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const BWAPI::UnitType depotType = self->getRace().getResourceDepot();
  if (!depotType.isValid() || depotType == BWAPI::UnitTypes::Unknown) return;
  const bool nexus = depotType == BWAPI::UnitTypes::Protoss_Nexus;
  const BWAPI::TilePosition mainBase = b.selfBase.isValid() ? b.selfBase : self->getStartLocation();
  if (!mainBase.isValid()) return;
  const BWAPI::Position mainPos = tileCenterPos(mainBase, 4, 3);

  ensureGroundDistFromMain(mainBase);

  std::vector<BWAPI::TilePosition> depots;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->getType().isResourceDepot()) depots.push_back(u->getTilePosition());
  }
  std::vector<BWAPI::TilePosition> otherDepots;
  std::vector<BWAPI::TilePosition> enemyBuildings;
  std::vector<BWAPI::TilePosition> allyBuildings;
  std::vector<BWAPI::TilePosition> allyWorkers;
  for (auto& u : BWAPI::Broodwar->getAllUnits())
  {
    if (!u || !u->exists()) continue;
    BWAPI::Player owner = u->getPlayer();
    if (!owner || owner == self) continue;
    const BWAPI::UnitType ut = u->getType();
    const BWAPI::TilePosition tp = u->getTilePosition();
    if (!tp.isValid()) continue;
    if (ut.isResourceDepot())
      otherDepots.push_back(tp);
    if (self->isEnemy(owner) && ut.isBuilding())
      enemyBuildings.push_back(tp);
    if (owner->isAlly(self))
    {
      if (ut.isBuilding()) allyBuildings.push_back(tp);
      else if (ut.isWorker()) allyWorkers.push_back(tp);
    }
  }
  std::vector<BWAPI::TilePosition> geysers;
  {
    const BWAPI::Unitset& gs = BWAPI::Broodwar->getStaticGeysers();
    for (auto& g : gs)
    {
      if (!g) continue;
      // The map's resource locations are known even before the scouting
      // Probe gets vision. A fogged geyser has no live unit position.
      const auto tile = g->exists() && g->getTilePosition().isValid() ? g->getTilePosition() : g->getInitialTilePosition();
      if (tile.isValid()) geysers.push_back(tile);
    }
  }

  // Known/suspected enemy bases for safety scoring.
  std::vector<BWAPI::TilePosition> enemyBases;
  if (b.enemyBase.isValid()) enemyBases.push_back(b.enemyBase);
  for (size_t i = 0; i < b.allStartLocations.size(); ++i)
  {
    const BWAPI::TilePosition& tp = b.allStartLocations[i];
    if (!tp.isValid() || tileDist(tp, mainBase) < 12.0) continue;
    if (b.allyExists && b.allyBase.isValid() && tileDist(tp, b.allyBase) < 12.0) continue;
    bool dup = false;
    for (size_t k = 0; k < enemyBases.size(); ++k)
      if (tileDist(tp, enemyBases[k]) < 4.0) { dup = true; break; }
    if (!dup && enemyBases.empty()) enemyBases.push_back(tp);
  }

  struct RankedSite
  {
    PlayerState::ExpansionSite site;
    double score;
  };
  std::vector<RankedSite> ranked;
  std::vector<BWAPI::TilePosition> consumed;
  // A mineral row can be mined from either side. Do not propose a second
  // Nexus on its far side just because the two depot centres are far apart.
  std::vector<BWAPI::TilePosition> served = depots;
  for (const auto& pb : pendingBuilds_)
    if (pb.type == depotType && pb.tile.isValid()) served.push_back(pb.tile);

  auto countClearMinerals = [&](const BWAPI::TilePosition& depotTile) -> int
  {
    int cnt = 0;
    for (size_t i = 0; i < b.mineralSpots.size(); ++i)
    {
      const BWAPI::TilePosition& mt = b.mineralSpots[i].tile;
      if (tileDist(mt, depotTile) <= 8.5 && isSameElevationLineClear(depotTile, mt, 2, 1))
        ++cnt;
    }
    return cnt;
  };

  auto tryAdd = [&](const BWAPI::TilePosition& desired, bool isStartLoc)
  {
    if (ranked.size() >= 16) return;
    if (!desired.isValid()) return;
    const int desiredLevel = BWAPI::Broodwar->getGroundHeight(desired.x, desired.y) / 2;

    // Gather resources on this level before evaluating legal depot footprints.
    std::vector<BWAPI::TilePosition> clusterMins;
    std::vector<BWAPI::TilePosition> clusterGas;
    double sumX = 0.0;
    double sumY = 0.0;
    double sumW = 0.0;
    for (size_t i = 0; i < b.mineralSpots.size(); ++i)
    {
      const BWAPI::TilePosition& mt = b.mineralSpots[i].tile;
      if (!mt.isValid() || tileDist(mt, desired) > 11.5) continue;
      if ((BWAPI::Broodwar->getGroundHeight(mt.x, mt.y) / 2) != desiredLevel) continue;
      if (nexus && std::any_of(served.begin(), served.end(), [&](const BWAPI::TilePosition& d) {
        return tileCenterPos(d, 4, 3).getDistance(tileCenterPos(mt, 2, 1)) <= 10.5 * 32 &&
               isSameElevationLineClear(d, mt, 2, 1);
      })) continue;
      clusterMins.push_back(mt);
      sumX += (mt.x + 1.0) * 1.0;
      sumY += (mt.y + 0.5) * 1.0;
      sumW += 1.0;
    }
    if (clusterMins.size() < 4) return;
    for (size_t i = 0; i < geysers.size(); ++i)
    {
      const BWAPI::TilePosition& gt = geysers[i];
      if (!gt.isValid() || tileDist(gt, desired) > 13.5) continue;
      if ((BWAPI::Broodwar->getGroundHeight(gt.x, gt.y) / 2) != desiredLevel) continue;
      clusterGas.push_back(gt);
      sumX += (gt.x + 2.0) * 1.5;
      sumY += (gt.y + 1.0) * 1.5;
      sumW += 1.5;
    }

    const int mw = BWAPI::Broodwar->mapWidth();
    const int mh = BWAPI::Broodwar->mapHeight();
    const int centX = static_cast<int>(sumX / sumW + 0.5);
    const int centY = static_cast<int>(sumY / sumW + 0.5);
    BWAPI::TilePosition build = BWAPI::TilePositions::None;
    double bestOptScore = -1e18;
    int bestMinerals = 0, bestGas = 0;
    std::unique_ptr<NexusMining> mining;
    if (nexus) mining.reset(new NexusMining(centX, centY, desiredLevel, clusterMins, clusterGas));
    // Search symmetrically around the centre, not the top-left corner of a 4x3 depot.
    const int xOrigin = centX - (nexus ? 2 : 0), yOrigin = centY - (nexus ? 1 : 0);

    for (int ty = yOrigin - 8; ty <= yOrigin + 8; ++ty)
    {
      for (int tx = xOrigin - 8; tx <= xOrigin + 8; ++tx)
      {
        if (tx < 2 || ty < 2 || tx + 4 >= mw - 2 || ty + 3 >= mh - 2) continue;
        if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != desiredLevel) continue;
        if ((BWAPI::Broodwar->getGroundHeight(tx + 3, ty) / 2) != desiredLevel) continue;
        if ((BWAPI::Broodwar->getGroundHeight(tx, ty + 2) / 2) != desiredLevel) continue;
        if ((BWAPI::Broodwar->getGroundHeight(tx + 3, ty + 2) / 2) != desiredLevel) continue;
        const BWAPI::TilePosition cand(tx, ty);
        if (!BWAPI::Broodwar->canBuildHere(cand, depotType)) continue;
        if (!isFootprintFree(cand, depotType, false)) continue;
        if (isTileBlocked(cand) || footprintHasCreep(cand, depotType)) continue;

        if (mining)
        {
          if (groundDistTiles(cand, 4, 3) < 0) continue;
          int minerals, gas;
          const double score = mining->score(cand, minerals, gas) + (isStartLoc && cand == desired ? 12 : 0);
          if (minerals >= 4 && score > bestOptScore)
          {
            bestOptScore = score;
            build = cand;
            bestMinerals = minerals;
            bestGas = gas;
          }
          continue;
        }

        const double dcx = tx + 2.0;
        const double dcy = ty + 1.5;
        int mCov = 0;
        double mDistSum = 0.0;
        for (size_t i = 0; i < clusterMins.size(); ++i)
        {
          const BWAPI::TilePosition& mt = clusterMins[i];
          if (tileDist(mt, cand) <= 9.0 && isSameElevationLineClear(cand, mt, 2, 1))
          {
            ++mCov;
            const double dx = dcx - (mt.x + 1.0);
            const double dy = dcy - (mt.y + 0.5);
            mDistSum += std::sqrt(dx * dx + dy * dy);
          }
        }
        if (mCov < 4) continue;

        int gCov = 0;
        double gDistSum = 0.0;
        for (size_t i = 0; i < clusterGas.size(); ++i)
        {
          const BWAPI::TilePosition& gt = clusterGas[i];
          if (tileDist(gt, cand) <= 10.5 && isSameElevationLineClear(cand, gt, 4, 2))
          {
            ++gCov;
            const double dx = dcx - (gt.x + 2.0);
            const double dy = dcy - (gt.y + 1.0);
            gDistSum += std::sqrt(dx * dx + dy * dy);
          }
        }

        // Check if the right-side 2x2 Comsat addon slot (tx + 4, ty + 1) is clear & buildable.
        bool comsatOk = (tx + 6 < mw - 1 && ty + 3 < mh - 1);
        for (int dy = 1; dy <= 2 && comsatOk; ++dy)
        {
          for (int dx = 4; dx <= 5 && comsatOk; ++dx)
          {
            const int ax = tx + dx;
            const int ay = ty + dy;
            if (!BWAPI::Broodwar->isBuildable(ax, ay, true)) { comsatOk = false; break; }
            if ((BWAPI::Broodwar->getGroundHeight(ax, ay) / 2) != desiredLevel) { comsatOk = false; break; }
          }
        }
        if (comsatOk)
        {
          for (size_t i = 0; i < clusterMins.size(); ++i)
          {
            const BWAPI::TilePosition& mt = clusterMins[i];
            if (mt.x < tx + 6 && tx + 4 < mt.x + 2 && mt.y < ty + 3 && ty + 1 < mt.y + 1)
            {
              comsatOk = false;
              break;
            }
          }
        }
        if (comsatOk)
        {
          for (size_t i = 0; i < clusterGas.size(); ++i)
          {
            const BWAPI::TilePosition& gt = clusterGas[i];
            if (gt.x < tx + 6 && tx + 4 < gt.x + 4 && gt.y < ty + 3 && ty + 1 < gt.y + 2)
            {
              comsatOk = false;
              break;
            }
          }
        }

        double optScore = static_cast<double>(mCov) * 25.0 +
                          static_cast<double>(gCov) * 35.0 +
                          (comsatOk ? 40.0 : 0.0) -
                          mDistSum - 1.6 * gDistSum;
        if (isStartLoc && cand == desired) optScore += 12.0;
        if (optScore > bestOptScore)
        {
          bestOptScore = optScore;
          build = cand;
        }
      }
    }
    if (!build.isValid()) return;
    if (tileDist(build, mainBase) < 11.0) return;
    if (b.allyExists && b.allyBase.isValid() && tileDist(build, b.allyBase) < 10.0) return;
    if (b.enemyBase.isValid() && tileDist(build, b.enemyBase) < 14.0) return;
    for (size_t i = 0; i < depots.size(); ++i)
      if (tileDist(depots[i], build) < 9.0) return;
    for (size_t i = 0; i < otherDepots.size(); ++i)
      if (tileDist(otherDepots[i], build) < 12.0) return;
    for (size_t i = 0; i < allyBuildings.size(); ++i)
      if (tileDist(allyBuildings[i], build) < 12.0) return;
    int nearAllyWorkers = 0;
    for (size_t i = 0; i < allyWorkers.size(); ++i)
      if (tileDist(allyWorkers[i], build) < 10.0) ++nearAllyWorkers;
    if (nearAllyWorkers >= 2) return;
    for (size_t i = 0; i < consumed.size(); ++i)
      if (tileDist(consumed[i], build) < 6.0) return;
    if (!BWAPI::Broodwar->canBuildHere(build, depotType)) return;

    const BWAPI::Position sitePos = tileCenterPos(build, 4, 3);
    // Strict ground reachability: reject islands or spots separated by rivers/cliffs.
    if (!BWAPI::Broodwar->hasPath(mainPos, sitePos)) return;
    const int gDist = groundDistTiles(build, 4, 3);
    if (gDist < 0) return;

    const int minNear = nexus ? bestMinerals : countClearMinerals(build);
    if (minNear < 4) return;

    int gasNear = bestGas;
    if (!nexus)
      for (const auto& gt : geysers)
        if (tileDist(gt, build) <= 10.5 && isSameElevationLineClear(build, gt, 4, 2)) ++gasNear;

    // Safety evaluation:
    //   - Hard-reject sites near enemy main/buildings or deep in the enemy half of the map.
    //   - Heavily penalize sites closer to the enemy base than to our main base.
    double dEnemy = -1.0;
    for (size_t i = 0; i < enemyBases.size(); ++i)
    {
      const double de = tileDist(build, enemyBases[i]);
      if (dEnemy < 0.0 || de < dEnemy) dEnemy = de;
    }
    double dEnemyBld = -1.0;
    for (size_t i = 0; i < enemyBuildings.size(); ++i)
    {
      const double de = tileDist(build, enemyBuildings[i]);
      if (dEnemyBld < 0.0 || de < dEnemyBld) dEnemyBld = de;
    }
    const double dMainStraight = tileDist(build, mainBase);
    if (dEnemy > 0.0 && dEnemy < 28.0) return;
    if (dEnemyBld > 0.0 && dEnemyBld < 20.0) return;
    if (depots.size() >= 3 && dEnemy > 0.0 && dEnemy < dMainStraight * 0.68) return;
    if (gDist > 160 && dEnemy > 0.0 && dEnemy < 58.0) return;

    consumed.push_back(build);
    if (nexus) served.push_back(build);

    int enemiesNear = 0;
    for (size_t i = 0; i < b.visibleEnemyPos.size(); ++i)
    {
      if (b.visibleEnemyPos[i].getDistance(sitePos) <= 18.0 * 32.0) ++enemiesNear;
    }

    const double gd = static_cast<double>(gDist);
    double score = gd;
    if (dEnemy > 0.0)
    {
      if (dEnemy < gd * 0.85)
        score += (gd * 0.85 - dEnemy) * 2.5 + 60.0;  // unsafe forward/enemy-side expansion
      else
        score -= std::min(dEnemy, 120.0) * 0.25;     // prefer safer back/side expansion
    }
    if (enemiesNear > 0) score += 80.0 + static_cast<double>(enemiesNear) * 15.0;
    if (gasNear > 0) score -= 4.0;

    PlayerState::ExpansionSite site;
    site.tile = build;
    site.pos = sitePos;
    site.distFromMain = gd;
    site.mineralsNear = minNear;
    site.gasNear = gasNear;
    ranked.push_back(RankedSite{ site, score });
  };

  // 1) Free start locations (collect all reachable ones before ranking).
  for (size_t i = 0; i < b.allStartLocations.size(); ++i)
  {
    const BWAPI::TilePosition& tp = b.allStartLocations[i];
    if (tileDist(tp, mainBase) < 12.0) continue;
    if (b.allyExists && b.allyBase.isValid() && tileDist(tp, b.allyBase) < 12.0) continue;
    if (b.enemyBase.isValid() && tileDist(tp, b.enemyBase) < 14.0) continue;
    tryAdd(tp, true);
  }

  // 2) Distinct mineral clusters sorted by true ground distance from main base (so natural
  //    expansions are always considered alongside start locations, and across-river patches
  //    with huge ground detours fall to the bottom).
  {
    std::vector<PlayerState::MineralSpot> seeds;
    for (size_t i = 0; i < b.mineralSpots.size(); ++i)
    {
      const PlayerState::MineralSpot& ms = b.mineralSpots[i];
      if (tileDist(ms.tile, mainBase) < 11.0) continue;
      if (b.allyExists && b.allyBase.isValid() && tileDist(ms.tile, b.allyBase) < 12.0) continue;
      if (b.enemyBase.isValid() && tileDist(ms.tile, b.enemyBase) < 14.0) continue;
      const int gd = groundDistTiles(ms.tile, 2, 1);
      if (gd < 0 || gd > 96) continue;
      bool nearDepot = false;
      for (size_t k = 0; k < depots.size(); ++k)
        if (tileDist(depots[k], ms.tile) < 9.0) { nearDepot = true; break; }
      if (nearDepot) continue;
      bool nearSeed = false;
      for (size_t k = 0; k < seeds.size(); ++k)
        if (tileDist(seeds[k].tile, ms.tile) < 7.0) { nearSeed = true; break; }
      if (!nearSeed) seeds.push_back(ms);
    }
    std::sort(seeds.begin(), seeds.end(), [&](const PlayerState::MineralSpot& a, const PlayerState::MineralSpot& c)
    {
      return groundDistTiles(a.tile, 2, 1) < groundDistTiles(c.tile, 2, 1);
    });
    for (size_t i = 0; i < seeds.size() && i < 16 && ranked.size() < 16; ++i)
      tryAdd(seeds[i].tile, false);
  }

  std::sort(ranked.begin(), ranked.end(),
            [](const RankedSite& a, const RankedSite& c) { return a.score < c.score; });
  for (size_t i = 0; i < ranked.size() && i < 4; ++i)
    b.expansionSites.push_back(ranked[i].site);
}

namespace
{
std::string jsonEsc(const std::string& v)
{
  std::string r;
  r.reserve(v.size() + 8);
  for (size_t i = 0; i < v.size(); ++i)
  {
    const char c = v[i];
    if (c == '"' || c == '\\') { r.push_back('\\'); r.push_back(c); }
    else if (c == '\n') r += "\\n";
    else if (c == '\r') { /* skip */ }
    else if (static_cast<unsigned char>(c) < 0x20)
    {
      char buf[8];
      std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
      r += buf;
    }
    else r.push_back(c);
  }
  return r;
}

std::string identityFields(const bwai::Identity& player)
{
  std::string s = "\"name\":\"" + jsonEsc(player.name) + "\",\"race\":\"" + player.race +
                  "\",\"displayName\":\"" + jsonEsc(player.displayName()) + "\"";
  if (!player.aiIntro.empty())
    s += ",\"originalName\":\"" + jsonEsc(player.originalName) + "\",\"aiIntro\":\"" + jsonEsc(player.aiIntro) + "\"";
  if (!player.aiVersion.empty()) s += ",\"aiVersion\":\"" + jsonEsc(player.aiVersion) + "\"";
  return s;
}

// A demand disappears when its command is accepted. Sample actual production
// separately so the HUD keeps showing each producer until the work finishes.
void appendProductionQueue(std::string& s, const Runtime& rt)
{
  using namespace BWAPI::UnitTypes;
  s += "  \"queue\": [";
  bool first = true;
  auto add = [&](int channel, const std::string& name, const char* status, int left, int total, int level = 0)
  {
    if (!first) s += ", ";
    first = false;
    s += std::string("{\"channel\":\"") + channelName(channel) + "\",\"name\":\"" + jsonEsc(name) +
         "\",\"status\":\"" + status + "\",\"progress\":";
    if (total > 0 && left > 0)
      s += std::to_string(std::max(0.0, 1.0 - static_cast<double>(left) / total));
    else
      s += "null";
    if (level > 0) s += ",\"level\":" + std::to_string(level);
    s += "}";
  };
  auto channel = [](BWAPI::UnitType t)
  {
    if (t.isWorker()) return ChWorker;
    if (!t.isBuilding()) return ChTrain;
    // A Hatchery becoming a Lair/Hive is an in-place upgrade, not a new base.
    return t.isResourceDepot() && t.whatBuilds().first.isWorker() ? ChExpand : ChBuild;
  };

  const auto self = BWAPI::Broodwar->self();
  if (self)
  {
    for (auto u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      const auto t = u->getType();
      const bool egg = t == Zerg_Egg || t == Zerg_Lurker_Egg || t == Zerg_Cocoon;
      if (egg || (t.isBuilding() && (!u->isCompleted() || u->isMorphing())))
      {
        auto target = u->getBuildType();
        if (!target.isValid() || target == BWAPI::UnitTypes::Unknown || target == None) target = t;
        const bool paused = t.getRace() == BWAPI::Races::Terran && !t.isAddon() && !u->isBeingConstructed();
        add(channel(target), target.getName(), paused ? "paused" : "active",
            u->getRemainingBuildTime(), target.buildTime());
        continue;
      }

      // Only the producer owns a training queue. Skip incomplete trainees and
      // construction workers, whose stale build slots can look like training.
      if (!u->isCompleted() || (!t.isBuilding() && t != Protoss_Carrier && t != Protoss_Reaver)) continue;
      const char* status = t.requiresPsi() && !u->isPowered() ? "paused" : "active";
      if (u->isTraining())
      {
        bool head = true;
        for (auto product : u->getTrainingQueue())
        {
          if (!product.isValid() || product == None || product == BWAPI::UnitTypes::Unknown || product.isBuilding()) continue;
          add(channel(product), product.getName(), head ? status : "queued",
              head ? u->getRemainingTrainTime() : 0, product.buildTime());
          head = false;
        }
      }
      if (u->isResearching())
      {
        const auto tech = u->getTech();
        if (tech != BWAPI::TechTypes::None && tech != BWAPI::TechTypes::Unknown)
          add(ChResearch, tech.getName(), status, u->getRemainingResearchTime(), tech.researchTime());
      }
      if (u->isUpgrading())
      {
        const auto upgrade = u->getUpgrade();
        if (upgrade != BWAPI::UpgradeTypes::None && upgrade != BWAPI::UpgradeTypes::Unknown)
        {
          const int level = rt.bb().upgradeLevelOf(upgrade) + 1;
          add(ChResearch, upgrade.getName(), status, u->getRemainingUpgradeTime(),
              upgrade.upgradeTime(level), upgrade.maxRepeats() > 1 ? level : 0);
        }
      }
    }
  }
  // sample() has already removed reservations whose exact footprint started.
  for (const auto& pb : rt.pendingBuilds_)
    add(channel(pb.type), pb.type.getName(), "travel", 0, 0);
  s += "],\n";
}
}  // namespace

// Writes a JSON snapshot of the read-only state for GUI / debugging (bwapi-data/write/state.json).
// Since 2026-12-22 it also carries the unit census, tech/upgrade progress, unfinished buildings,
// pending construction reservations, blacklisted tiles and per-channel executor state.
void Runtime::exportStateSnapshot()
{
  const PlayerState& b = bb_;
  std::string s;
  s.reserve(4096);
  s += "{\n";
  s += std::string("  \"aiName\": \"") + raceStrategy_->aiName() + "\",\n";
  s += "  \"allies\": " + participantList("ally") + ",\n";
  s += "  \"enemies\": " + participantList("enemy") + ",\n";
  s += "  \"frame\": " + std::to_string(b.frame) + ",\n";
  s += "  \"seconds\": " + std::to_string(static_cast<int>(b.seconds)) + ",\n";
  s += "  \"minerals\": " + std::to_string(b.minerals) + ",\n";
  s += "  \"gas\": " + std::to_string(b.gas) + ",\n";
  s += "  \"supplyUsed\": " + std::to_string(static_cast<int>(b.supplyUsed + 0.001)) + ",\n";
  s += "  \"supplyTotal\": " + std::to_string(static_cast<int>(b.supplyTotal + 0.001)) + ",\n";
  s += "  \"workers\": " + std::to_string(b.workers) + ",\n";
  s += "  \"mineralWorkers\": " + std::to_string(b.mineralWorkers) + ",\n";
  s += "  \"gasWorkers\": " + std::to_string(b.gasWorkers) + ",\n";
  s += "  \"idleWorkers\": " + std::to_string(b.idleWorkers) + ",\n";
  s += "  \"localMinerals\": " + std::to_string(b.localMineralPatches) + ",\n";
  s += "  \"localGeysers\": " + std::to_string(b.localGeysers) + ",\n";
  s += "  \"optimalWorkers\": " + std::to_string(b.optimalWorkers) + ",\n";
  s += "  \"baseWorkers\": [";
  for (size_t i = 0; i < b.baseWorkerCounts.size(); ++i)
  {
    if (i) s += ", ";
    s += std::to_string(b.baseWorkerCounts[i]);
  }
  s += "],\n";
  s += "  \"armySupply\": " + std::to_string(static_cast<int>(b.armySupply)) + ",\n";
  s += "  \"enemyArmySupplyVisible\": " + std::to_string(static_cast<int>(b.enemyArmySupplyVisible)) + ",\n";
  s += "  \"enemyAirSupply\": " + std::to_string(static_cast<int>(b.enemyAirSupplyPeak)) + ",\n";
  s += "  \"enemyRaces\": [";
  {
    bool first = true;
    if (b.enemyHasTerran) { s += "\"Terran\""; first = false; }
    if (b.enemyHasProtoss) { if (!first) s += ", "; s += "\"Protoss\""; first = false; }
    if (b.enemyHasZerg) { if (!first) s += ", "; s += "\"Zerg\""; }
  }
  s += "],\n";
  s += std::string("  \"mode\": \"") + b.mode + "\",\n";
  s += std::string("  \"order\": \"") + b.order.kind + "\",\n";
  s += std::string("  \"apmMode\": \"") + apm_.mode() + "\",\n";
  s += "  \"apmCap\": " + std::to_string(apm_.cap()) + ",\n";
  s += "  \"apm\": " + std::to_string(apm_.currentApm(b.frame)) + ",\n";
  s += "  \"bwapiApm\": " + std::to_string(BWAPI::Broodwar->getAPM(false)) + ",\n";
  s += "  \"apmDropped\": " + std::to_string(apm_.droppedWindow(b.frame)) + ",\n";
  s += "  \"apmDroppedTotal\": " + std::to_string(apm_.droppedTotal()) + ",\n";
  {
    const char* phaseName = "idle";
    switch (strikePhase_)
    {
      case StrikePhase::Rally:   phaseName = "rally"; break;
      case StrikePhase::Advance: phaseName = "advance"; break;
      case StrikePhase::Assault: phaseName = "assault"; break;
      case StrikePhase::Retreat: phaseName = "retreat"; break;
      default:                   phaseName = "idle"; break;
    }
    s += std::string("  \"strikePhase\": \"") + phaseName + "\",\n";
    s += "  \"strikeSupply\": " + std::to_string(static_cast<int>(lastStrikeSupply_ + 0.5)) + ",\n";
    s += "  \"reserveSupply\": " + std::to_string(static_cast<int>(lastReserveSupply_ + 0.5)) + ",\n";
  }
  s += "  \"armyCenter\": ";
  if (b.armyCenterValid)
    s += "[" + std::to_string(b.armyCenter.x) + ", " + std::to_string(b.armyCenter.y) + "],\n";
  else
    s += "null,\n";
  s += "  \"expansionSites\": [";
  for (size_t i = 0; i < b.expansionSites.size(); ++i)
  {
    const PlayerState::ExpansionSite& e = b.expansionSites[i];
    if (i) s += ", ";
    s += "{\"x\": " + std::to_string(e.tile.x) + ", \"y\": " + std::to_string(e.tile.y) +
         ", \"minerals\": " + std::to_string(e.mineralsNear) + ", \"gas\": " + std::to_string(e.gasNear) +
         ", \"dist\": " + std::to_string(static_cast<int>(e.distFromMain)) + "}";
  }
  s += "],\n";
  s += "  \"visibleEnemies\": " + std::to_string(b.visibleEnemyPos.size()) + ",\n";
  s += "  \"threatLevel\": " + std::to_string(b.threatLevel) + ",\n";

  // owned unit census: type -> count (completed + under construction + training queue)
  s += "  \"units\": {";
  {
    bool first = true;
    for (std::map<int, int>::const_iterator it = b.allCount.begin(); it != b.allCount.end(); ++it)
    {
      if (!first) s += ", ";
      first = false;
      s += "\"" + BWAPI::UnitType(it->first).getName() + "\": " + std::to_string(it->second);
    }
  }
  s += "},\n";

  // completed techs / upgrades and what is being researched right now
  s += "  \"techs\": [";
  {
    bool first = true;
    for (std::set<int>::const_iterator it = b.techDone.begin(); it != b.techDone.end(); ++it)
    {
      if (!first) s += ", ";
      first = false;
      s += "\"" + BWAPI::TechType(*it).getName() + "\"";
    }
  }
  s += "],\n";
  s += "  \"upgrades\": [";
  {
    bool first = true;
    for (std::set<int>::const_iterator it = b.upgradeDone.begin(); it != b.upgradeDone.end(); ++it)
    {
      if (!first) s += ", ";
      first = false;
      const BWAPI::UpgradeType uu(*it);
      const int ulvl = b.upgradeLevelOf(uu);
      s += "\"" + uu.getName() + ((uu.maxRepeats() > 1) ? (" Lv" + std::to_string(ulvl)) : "") + "\"";
    }
  }
  s += "],\n";
  s += "  \"researching\": [";
  {
    bool first = true;
    for (std::set<int>::const_iterator it = b.researchingTechs.begin(); it != b.researchingTechs.end(); ++it)
    {
      if (!first) s += ", ";
      first = false;
      s += "\"" + BWAPI::TechType(*it).getName() + "\"";
    }
  }
  s += "],\n";
  s += "  \"upgrading\": [";
  {
    bool first = true;
    for (std::set<int>::const_iterator it = b.upgradingUpgrades.begin(); it != b.upgradingUpgrades.end(); ++it)
    {
      if (!first) s += ", ";
      first = false;
      const BWAPI::UpgradeType uu(*it);
      const int nextLvl = b.upgradeLevelOf(uu) + 1;
      s += "\"" + uu.getName() + ((uu.maxRepeats() > 1) ? (" Lv" + std::to_string(nextLvl)) : "") + "\"";
    }
  }
  s += "],\n";

  // own incomplete buildings (builder=true means an SCV/Probe is actively constructing it)
  s += "  \"unfinished\": [";
  {
    bool first = true;
    for (size_t i = 0; i < b.unfinishedBuildings.size(); ++i)
    {
      BWAPI::Unit u = b.unfinishedBuildings[i];
      if (!u || !u->exists()) continue;
      const BWAPI::Unit bu = u->getBuildUnit();
      const bool buildingNow = bu && bu->exists() && bu->isConstructing();
      const int maxHp = u->getType().maxHitPoints();
      const int hpPct = (maxHp > 0) ? (u->getHitPoints() * 100 / maxHp) : 0;
      if (!first) s += ", ";
      first = false;
      s += "{\"type\": \"" + u->getType().getName() + "\", \"x\": " + std::to_string(u->getTilePosition().x) +
           ", \"y\": " + std::to_string(u->getTilePosition().y) +
           ", \"hp\": " + std::to_string(hpPct) +
           ", \"builder\": " + (buildingNow ? "true" : "false") + "}";
    }
  }
  s += "],\n";

  // workers dispatched to a construction site that does not exist yet
  s += "  \"pendingBuilds\": [";
  for (size_t i = 0; i < pendingBuilds_.size(); ++i)
  {
    const PendingBuild& pb = pendingBuilds_[i];
    if (i) s += ", ";
    s += "{\"type\": \"" + pb.type.getName() + "\", \"x\": " + std::to_string(pb.tile.x) +
         ", \"y\": " + std::to_string(pb.tile.y) + ", \"label\": \"" + pb.label + "\"}";
  }
  s += "],\n";

  // tile blacklist (recently failed placements)
  s += "  \"blockedTiles\": [";
  for (size_t i = 0; i < blockedTiles_.size(); ++i)
  {
    if (i) s += ", ";
    s += "{\"x\": " + std::to_string(blockedTiles_[i].tile.x) + ", \"y\": " + std::to_string(blockedTiles_[i].tile.y) +
         ", \"untilFrame\": " + std::to_string(blockedTiles_[i].untilFrame) + "}";
  }
  s += "],\n";

  appendProductionQueue(s, *this);

  // executor channels: in-flight demand + frames until the next retry
  s += "  \"channels\": {";
  for (int ch = 0; ch < ChCount; ++ch)
  {
    if (ch) s += ", ";
    s += std::string("\"") + channelName(ch) + "\": ";
    if (channelDebug[ch].active)
    {
      int retry = channelDebug[ch].nextFrame - b.frame;
      if (retry < 0) retry = 0;
      s += "{\"label\": \"" + channelDebug[ch].label + "\", \"retryInFrames\": " + std::to_string(retry) + "}";
    }
    else
    {
      s += "null";
    }
  }
  s += "}\n";
  s += "}\n";

  const char* tmpPath = "bwapi-data/write/state.json.tmp";
  FILE* f = std::fopen(tmpPath, "wb");
  if (!f) return;
  std::fwrite(s.c_str(), 1, s.size(), f);
  std::fclose(f);
  MoveFileExA(tmpPath, "bwapi-data/write/state.json", MOVEFILE_REPLACE_EXISTING);
}

// Writes the black box: the last 200 events (scai.log lines + command trace) with timestamps.
void Runtime::exportBlackBox()
{
  std::string s;
  s.reserve(8192);
  s += "{\n";
  s += "  \"time\": \"" + timeStamp() + "\",\n";
  s += "  \"frame\": " + std::to_string(bb_.frame) + ",\n";
  s += "  \"seconds\": " + std::to_string(static_cast<int>(bb_.seconds)) + ",\n";
  s += "  \"minerals\": " + std::to_string(bb_.minerals) + ",\n";
  s += "  \"gas\": " + std::to_string(bb_.gas) + ",\n";
  s += "  \"supplyUsed\": " + std::to_string(static_cast<int>(bb_.supplyUsed + 0.001)) + ",\n";
  s += "  \"supplyTotal\": " + std::to_string(static_cast<int>(bb_.supplyTotal + 0.001)) + ",\n";
  s += std::string("  \"mode\": \"") + bb_.mode + "\",\n";
  s += std::string("  \"order\": \"") + bb_.order.kind + "\",\n";
  s += "  \"events\": [\n";
  for (size_t i = 0; i < eventRing_.size(); ++i)
  {
    s += "    \"" + jsonEsc(eventRing_[i]) + "\"";
    if (i + 1 < eventRing_.size()) s += ",";
    s += "\n";
  }
  s += "  ]\n";
  s += "}\n";
  const char* tmpPath = "bwapi-data/write/blackbox.json.tmp";
  FILE* f = std::fopen(tmpPath, "wb");
  if (!f) return;
  std::fwrite(s.c_str(), 1, s.size(), f);
  std::fclose(f);
  MoveFileExA(tmpPath, "bwapi-data/write/blackbox.json", MOVEFILE_REPLACE_EXISTING);
}

namespace
{
std::string fileTimestamp()
{
  SYSTEMTIME st;
  GetLocalTime(&st);
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04u%02u%02u_%02u%02u%02u",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  return std::string(buf);
}

std::string fmtClock(int sec)
{
  if (sec < 0) sec = 0;
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%02d:%02d", sec / 60, sec % 60);
  return std::string(buf);
}

std::string fmtFixed1(double v)
{
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.1f", v);
  return std::string(buf);
}

std::string fmtFixed2(double v)
{
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.2f", v);
  return std::string(buf);
}

std::string sanitizeFileToken(const std::string& s)
{
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i)
  {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')
      out.push_back(static_cast<char>(c));
    else if (c == ' ' || c == '.')
      out.push_back('_');
  }
  if (out.empty()) out = "ai";
  return out;
}

const char* strikePhaseStr(StrikePhase p)
{
  switch (p)
  {
    case StrikePhase::Rally:   return "rally";
    case StrikePhase::Advance: return "advance";
    case StrikePhase::Assault: return "assault";
    case StrikePhase::Retreat: return "retreat";
    default:                   return "idle";
  }
}

std::string classifyBattleZone(const PlayerState& b, const BWAPI::Position& pos)
{
  if (!pos.isValid()) return "unknown";
  for (size_t i = 0; i < b.ownDepotPos.size(); ++i)
  {
    if (pos.getDistance(b.ownDepotPos[i]) <= 22.0 * 32.0) return "self_base";
  }
  if (b.selfBase.isValid())
  {
    const BWAPI::Position selfPos(b.selfBase.x * 32 + 64, b.selfBase.y * 32 + 48);
    if (pos.getDistance(selfPos) <= 22.0 * 32.0) return "self_base";
  }
  for (size_t i = 0; i < b.allyDepotPos.size(); ++i)
  {
    if (pos.getDistance(b.allyDepotPos[i]) <= 24.0 * 32.0) return "ally_base";
  }
  if (b.allyExists && b.allyBase.isValid())
  {
    const BWAPI::Position allyPos(b.allyBase.x * 32 + 64, b.allyBase.y * 32 + 48);
    if (pos.getDistance(allyPos) <= 24.0 * 32.0) return "ally_base";
  }
  if (b.enemyBase.isValid())
  {
    const BWAPI::Position enemyPos(b.enemyBase.x * 32 + 64, b.enemyBase.y * 32 + 48);
    if (pos.getDistance(enemyPos) <= 28.0 * 32.0) return "enemy_base";
  }
  return "midfield";
}

double computeTradeRatio(double enemyVal, double denomVal)
{
  if (denomVal > 0.0) return enemyVal / denomVal;
  return (enemyVal > 0.0) ? 99.0 : 1.0;
}

bool isMajorBattle(const Runtime::BattleRecord& br)
{
  const double selfVal = static_cast<double>(br.selfLostM) + static_cast<double>(br.selfLostG) * 1.5;
  const double allyVal = static_cast<double>(br.allyLostM) + static_cast<double>(br.allyLostG) * 1.5;
  const double enemyVal = static_cast<double>(br.enemyLostM) + static_cast<double>(br.enemyLostG) * 1.5;
  return (selfVal + enemyVal) >= 300.0 ||
         (allyVal + enemyVal) >= 500.0 ||
         br.selfBasesLost > 0 || br.enemyBasesLost > 0 ||
         br.selfWorkersLost >= 3 || br.enemyWorkersLost >= 3;
}
}  // namespace

void Runtime::onUnitDestroy(BWAPI::Unit unit)
{
  if (!unit || BWAPI::Broodwar->isReplay()) return;
  BWAPI::Player self = BWAPI::Broodwar->self();
  BWAPI::Player owner = unit->getPlayer();
  if (!self || !owner || owner->isNeutral()) return;

  const bool isSelf = (owner == self);
  const bool isAlly = (!isSelf && owner->isAlly(self));
  const bool isEnemy = (!isSelf && self->isEnemy(owner));
  if (!isSelf && !isAlly && !isEnemy) return;

  if (isEnemy)
  {
    enemyBcSeenFrame_.erase(unit->getID());
    enemyHeavyAirSeenFrame_.erase(unit->getID());
  }
  const BWAPI::UnitType ut = unit->getType();
  const int m = ut.mineralPrice();
  const int g = ut.gasPrice();
  const double sup = static_cast<double>(ut.supplyRequired()) * 0.5;
  if (m <= 0 && g <= 0 && sup <= 0.0) return;

  auto player = reviewPlayers_.find(owner->getID());
  if (player != reviewPlayers_.end())
  {
    auto& loss = player->second;
    loss.lostM += m;
    loss.lostG += g;
    if (ut.isWorker()) ++loss.workersLost;
    if (ut.isResourceDepot()) ++loss.basesLost;
  }

  if (isSelf)
  {
    cumSelfLostM_ += m;
    cumSelfLostG_ += g;
    cumSelfLostSup_ += sup;
    if (ut.isWorker()) ++cumSelfWorkersLost_;
    if (ut.isResourceDepot()) ++cumSelfBasesLost_;
  }
  else if (isAlly)
  {
    cumAllyLostM_ += m;
    cumAllyLostG_ += g;
    cumAllyLostSup_ += sup;
  }
  else
  {
    cumEnemyLostM_ += m;
    cumEnemyLostG_ += g;
    cumEnemyLostSup_ += sup;
    if (ut.isWorker()) ++cumEnemyWorkersLost_;
    if (ut.isResourceDepot()) ++cumEnemyBasesLost_;
  }

  const BWAPI::Position pos = unit->getPosition();
  if (!pos.isValid()) return;

  const int frame = BWAPI::Broodwar->getFrameCount();
  const int sec = frame / 24;

  int matchIdx = -1;
  double bestDist = 24.0 * 32.0 + 1.0;
  for (size_t i = 0; i < battles_.size(); ++i)
  {
    BattleRecord& br = battles_[i];
    if (br.finalized || (frame - br.lastFrame) > 336 || br.events <= 0) continue;
    const BWAPI::Position cent(static_cast<int>(br.sumX / br.events), static_cast<int>(br.sumY / br.events));
    const double d = pos.getDistance(cent);
    if (d <= 24.0 * 32.0 && d < bestDist)
    {
      bestDist = d;
      matchIdx = static_cast<int>(i);
    }
  }

  auto scanLocalForces = [&](const BWAPI::Position& center,
                             double& outSelfSup, double& outAllySup, double& outEnemySup,
                             std::map<std::string, int>* outSelfComp,
                             std::map<std::string, int>* outEnemyComp)
  {
    outSelfSup = 0.0;
    outAllySup = 0.0;
    outEnemySup = 0.0;
    if (!center.isValid()) return;
    const BWAPI::Unitset nearby = BWAPI::Broodwar->getUnitsInRadius(center, 22 * 32);
    for (auto& nu : nearby)
    {
      if (!nu || !nu->exists()) continue;
      BWAPI::Player np = nu->getPlayer();
      if (!np || np->isNeutral()) continue;
      const BWAPI::UnitType nt = nu->getType();
      double nsup = 0.0;
      if (nt == BWAPI::UnitTypes::Terran_Bunker)
      {
        nsup = 2.0 * static_cast<double>(nu->getLoadedUnits().size());
      }
      else
      {
        if (nt.isWorker() || nt.isBuilding() || nt.isBeacon() || nt.isSpecialBuilding()) continue;
        if (nt.supplyRequired() <= 0) continue;
        nsup = static_cast<double>(nt.supplyRequired()) * 0.5;
      }
      if (nsup <= 0.0) continue;
      if (np == self)
      {
        outSelfSup += nsup;
        if (outSelfComp) (*outSelfComp)[nt.getName()] += 1;
      }
      else if (np->isAlly(self))
      {
        outAllySup += nsup;
      }
      else if (self->isEnemy(np))
      {
        outEnemySup += nsup;
        if (outEnemyComp) (*outEnemyComp)[nt.getName()] += 1;
      }
    }
  };

  if (matchIdx < 0)
  {
    if (battles_.size() >= 96)
    {
      int pruneIdx = -1;
      for (size_t i = 0; i < battles_.size(); ++i)
      {
        if (battles_[i].finalized && !isMajorBattle(battles_[i]))
        {
          pruneIdx = static_cast<int>(i);
          break;
        }
      }
      if (pruneIdx < 0) return;
      battles_.erase(battles_.begin() + static_cast<std::ptrdiff_t>(pruneIdx));
    }

    BattleRecord br;
    br.id = nextBattleId_++;
    br.startFrame = frame;
    br.lastFrame = frame;
    br.startSec = sec;
    br.endSec = sec;
    br.zone = classifyBattleZone(bb_, pos);
    br.mode = bb_.mode;
    br.order = bb_.order.kind;
    br.strikePhase = strikePhaseStr(strikePhase_);
    if (bb_.armyCenterValid)
      br.armyCenterTile = BWAPI::TilePosition(bb_.armyCenter.x / 32, bb_.armyCenter.y / 32);
    if (homeGuardPos_.isValid())
      br.homeGuardTile = BWAPI::TilePosition(homeGuardPos_.x / 32, homeGuardPos_.y / 32);
    if (!strikeSquadIds_.empty())
    {
      double sx = 0.0, sy = 0.0;
      int sc = 0;
      for (std::set<int>::const_iterator it = strikeSquadIds_.begin(); it != strikeSquadIds_.end(); ++it)
      {
        BWAPI::Unit su = BWAPI::Broodwar->getUnit(*it);
        if (su && su->exists())
        {
          sx += su->getPosition().x;
          sy += su->getPosition().y;
          ++sc;
        }
      }
      if (sc > 0)
        br.strikeCenterTile = BWAPI::TilePosition(static_cast<int>(sx / sc) / 32,
                                                  static_cast<int>(sy / sc) / 32);
    }
    br.strikeSupply = lastStrikeSupply_;
    br.reserveSupply = lastReserveSupply_;

    scanLocalForces(pos, br.initLocalSelfSup, br.initLocalAllySup, br.initLocalEnemySup,
                    &br.initSelfComp, &br.initEnemyComp);
    br.peakLocalSelfSup = br.initLocalSelfSup;
    br.peakLocalAllySup = br.initLocalAllySup;
    br.peakLocalEnemySup = br.initLocalEnemySup;
    br.lastPeakScanFrame = frame;

    battles_.push_back(br);
    matchIdx = static_cast<int>(battles_.size()) - 1;
  }

  BattleRecord& br = battles_[static_cast<size_t>(matchIdx)];
  br.sumX += static_cast<double>(pos.x);
  br.sumY += static_cast<double>(pos.y);
  ++br.events;
  br.lastFrame = frame;
  br.endSec = sec;

  const std::string uname = ut.getName();
  if (isSelf)
  {
    br.selfLostM += m;
    br.selfLostG += g;
    br.selfLostSup += sup;
    if (ut.isWorker()) ++br.selfWorkersLost;
    if (ut.isResourceDepot()) ++br.selfBasesLost;
    br.selfLostUnits[uname] += 1;
  }
  else if (isAlly)
  {
    br.allyLostM += m;
    br.allyLostG += g;
    br.allyLostSup += sup;
    if (ut.isWorker()) ++br.allyWorkersLost;
    if (ut.isResourceDepot()) ++br.allyBasesLost;
  }
  else
  {
    br.enemyLostM += m;
    br.enemyLostG += g;
    br.enemyLostSup += sup;
    if (ut.isWorker()) ++br.enemyWorkersLost;
    if (ut.isResourceDepot()) ++br.enemyBasesLost;
    br.enemyLostUnits[uname] += 1;
  }

  if (frame - br.lastPeakScanFrame >= 24 && br.events > 0)
  {
    const BWAPI::Position cent(static_cast<int>(br.sumX / br.events), static_cast<int>(br.sumY / br.events));
    double curSelf = 0.0, curAlly = 0.0, curEnemy = 0.0;
    scanLocalForces(cent, curSelf, curAlly, curEnemy, nullptr, nullptr);
    if (curSelf > br.peakLocalSelfSup) br.peakLocalSelfSup = curSelf;
    if (curAlly > br.peakLocalAllySup) br.peakLocalAllySup = curAlly;
    if (curEnemy > br.peakLocalEnemySup) br.peakLocalEnemySup = curEnemy;
    br.lastPeakScanFrame = frame;
  }
}

// One character per build tile for a lightweight terrain backdrop. Movement
// samples are stored separately in sparse 4x4-tile bins, bounded by map size.
void Runtime::sampleReview()
{
  const int w = BWAPI::Broodwar->mapWidth(), h = BWAPI::Broodwar->mapHeight();
  if (w <= 0 || h <= 0) return;
  if (reviewTerrain_.empty())
  {
    reviewTerrain_.reserve(w * h);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x)
        reviewTerrain_ += BWAPI::Broodwar->isWalkable(x*4+2, y*4+2)
            ? char('1' + std::min(2, BWAPI::Broodwar->getGroundHeight(x, y) / 2)) : '0';
  }
  for (auto& entry : reviewPlayers_)
  {
    auto p = BWAPI::Broodwar->getPlayer(entry.first);
    if (!p) continue;
    auto& data = entry.second;
    if (data.race == "U") data.race = raceToShort(p->getRace());
    double strength = 0;
    std::map<int, BWAPI::TilePosition> current;
    for (auto u : p->getUnits())
    {
      if (!u || !u->exists() || !u->isCompleted() || u->isLoaded() ||
          !isCombatType(u->getType()) || !u->getPosition().isValid()) continue;
      const BWAPI::TilePosition pos(u->getPosition());
      const auto previous = data.lastPositions.find(u->getID());
      // No invented paths through fog, and no repeated hits for parked units.
      if (previous != data.lastPositions.end() && previous->second != pos)
        ++data.visits[(pos.y / 4) * ((w + 3) / 4) + pos.x / 4];
      current[u->getID()] = pos;
      strength += u->getType().supplyRequired() * 0.5;
    }
    data.lastPositions.swap(current);
    data.peakArmy = std::max(data.peakArmy, strength);
  }
}

void Runtime::updateBattleTelemetry()
{
  if (bb_.frame >= nextReviewFrame_ && !reviewPlayers_.empty())
  {
    sampleReview();
    nextReviewFrame_ = bb_.frame + 72;
  }
  for (size_t i = 0; i < battles_.size(); ++i)
  {
    BattleRecord& br = battles_[i];
    if (!br.finalized && (bb_.frame - br.lastFrame) > 336)
      br.finalized = true;
    if (br.finalized && isMajorBattle(br) && !br.logged)
    {
      br.logged = true;
      const int tx = (br.events > 0) ? (static_cast<int>(br.sumX / br.events) / 32) : 0;
      const int ty = (br.events > 0) ? (static_cast<int>(br.sumY / br.events) / 32) : 0;
      const double selfVal = static_cast<double>(br.selfLostM) + static_cast<double>(br.selfLostG) * 1.5;
      const double enemyVal = static_cast<double>(br.enemyLostM) + static_cast<double>(br.enemyLostG) * 1.5;
      const double ratio = computeTradeRatio(enemyVal, selfVal);
      logLine("battle #" + std::to_string(br.id) + " [" + fmtClock(br.startSec) + "-" + fmtClock(br.endSec) +
              "] @" + br.zone + "(" + std::to_string(tx) + "," + std::to_string(ty) + ") " +
              br.mode + "/" + br.strikePhase +
              ": self=-" + std::to_string(br.selfLostM) + "m/-" + std::to_string(br.selfLostG) + "g(-" +
              fmtFixed1(br.selfLostSup) + "s) enemy=-" + std::to_string(br.enemyLostM) + "m/-" +
              std::to_string(br.enemyLostG) + "g(-" + fmtFixed1(br.enemyLostSup) + "s) ratio=" +
              fmtFixed2(ratio) + " local=(self=" + fmtFixed1(br.peakLocalSelfSup) +
              ",ally=" + fmtFixed1(br.peakLocalAllySup) + ",enemy=" + fmtFixed1(br.peakLocalEnemySup) +
              ",res=" + fmtFixed1(br.reserveSupply) + ")");
    }
  }

  const int sec = static_cast<int>(bb_.seconds);
  if (sec >= lastTimelineSec_ + 60 && sec >= 60)
    recordTimelinePoint(sec);

  if (bb_.frame - lastReportExportFrame_ >= 720)
    exportMatchReport(false, false);
}

void Runtime::recordTimelinePoint(int sec)
{
  if (timeline_.size() >= 180) return;
  TimelinePoint tp;
  tp.sec = sec;
  tp.minerals = bb_.minerals;
  tp.gas = bb_.gas;
  tp.supplyUsed = static_cast<int>(bb_.supplyUsed + 0.001);
  tp.supplyTotal = static_cast<int>(bb_.supplyTotal + 0.001);
  tp.workers = bb_.workers;
  tp.mineralWorkers = bb_.mineralWorkers;
  tp.gasWorkers = bb_.gasWorkers;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (self)
  {
    const BWAPI::UnitType depot = self->getRace().getResourceDepot();
    const BWAPI::UnitType ref = self->getRace().getRefinery();
    tp.bases = (depot.isValid() && depot != BWAPI::UnitTypes::Unknown) ? countOwn(depot, true) : 0;
    tp.refineries = (ref.isValid() && ref != BWAPI::UnitTypes::Unknown) ? countOwn(ref, true) : 0;
  }
  tp.mode = bb_.mode;
  tp.order = bb_.order.kind;
  tp.strikePhase = strikePhaseStr(strikePhase_);
  tp.armySupply = bb_.armySupply;
  tp.strikeSupply = lastStrikeSupply_;
  tp.reserveSupply = lastReserveSupply_;
  if (bb_.armyCenterValid)
    tp.armyCenterTile = BWAPI::TilePosition(bb_.armyCenter.x / 32, bb_.armyCenter.y / 32);
  if (homeGuardPos_.isValid())
    tp.homeGuardTile = BWAPI::TilePosition(homeGuardPos_.x / 32, homeGuardPos_.y / 32);
  tp.cumSelfLostM = cumSelfLostM_;
  tp.cumSelfLostG = cumSelfLostG_;
  tp.cumEnemyLostM = cumEnemyLostM_;
  tp.cumEnemyLostG = cumEnemyLostG_;
  tp.baseWorkers = bb_.baseWorkerCounts;
  for (size_t i = 0; i < bb_.combatUnits.size(); ++i)
  {
    BWAPI::Unit cu = bb_.combatUnits[i];
    if (cu && cu->exists()) tp.armyComp[cu->getType().getName()] += 1;
  }
  timeline_.push_back(tp);
  lastTimelineSec_ = sec;
}

void Runtime::exportMatchReport(bool isFinal, bool isWinner)
{
  lastReportExportFrame_ = bb_.frame;

  auto appendIntMap = [](std::string& dst, const std::map<std::string, int>& mp)
  {
    dst += "{";
    bool first = true;
    for (std::map<std::string, int>::const_iterator it = mp.begin(); it != mp.end(); ++it)
    {
      if (!first) dst += ", ";
      first = false;
      dst += "\"" + jsonEsc(it->first) + "\": " + std::to_string(it->second);
    }
    dst += "}";
  };
  auto appendTile = [](std::string& dst, const BWAPI::TilePosition& tp)
  {
    if (tp.isValid())
      dst += "[" + std::to_string(tp.x) + ", " + std::to_string(tp.y) + "]";
    else
      dst += "null";
  };

  std::vector<const BattleRecord*> reportBattles;
  int majorCount = 0;
  for (size_t i = 0; i < battles_.size(); ++i)
  {
    const bool maj = isMajorBattle(battles_[i]);
    if (maj) ++majorCount;
    if (maj || (!battles_[i].finalized && battles_[i].events >= 2))
      reportBattles.push_back(&battles_[i]);
  }

  const double totSelfVal = static_cast<double>(cumSelfLostM_) + static_cast<double>(cumSelfLostG_) * 1.5;
  const double totAllyVal = static_cast<double>(cumAllyLostM_) + static_cast<double>(cumAllyLostG_) * 1.5;
  const double totEnemyVal = static_cast<double>(cumEnemyLostM_) + static_cast<double>(cumEnemyLostG_) * 1.5;

  std::string s;
  s.reserve(32768);
  s += "{\n";
  s += "  \"meta\": {\n";
  s += "    \"mapWidth\": " + std::to_string(BWAPI::Broodwar->mapWidth()) + ",\n";
  s += "    \"mapHeight\": " + std::to_string(BWAPI::Broodwar->mapHeight()) + ",\n";
  s += "    \"timestamp\": \"" + jsonEsc(isoTimestamp()) + "\",\n";
  s += "    \"playerId\": \"" + jsonEsc(matchSelfName_) + "\",\n";
  s += "    \"selfRace\": \"" + jsonEsc(matchSelfRace_) + "\",\n";
  s += "    \"map\": \"" + jsonEsc(matchMapName_) + "\",\n";
  s += "    \"final\": " + std::string(isFinal ? "true" : "false") + ",\n";
  s += "    \"winner\": " + std::string(isFinal ? (isWinner ? "true" : "false") : "null") + ",\n";
  s += "    \"durationSec\": " + std::to_string(static_cast<int>(bb_.seconds)) + ",\n";
  s += "    \"apmMode\": \"" + jsonEsc(apm_.mode()) + "\",\n";
  s += "    \"selfBase\": "; appendTile(s, bb_.selfBase); s += ",\n";
  s += "    \"allyBase\": "; appendTile(s, bb_.allyBase); s += ",\n";
  s += "    \"enemyBase\": "; appendTile(s, bb_.enemyBase); s += ",\n";
  s += "    \"allies\": " + participantList("ally") + ",\n";
  s += "    \"enemies\": " + participantList("enemy") + "\n";
  s += "  },\n";

  s += "  \"totals\": {\n";
  s += "    \"selfLostM\": " + std::to_string(cumSelfLostM_) + ",\n";
  s += "    \"selfLostG\": " + std::to_string(cumSelfLostG_) + ",\n";
  s += "    \"selfLostSup\": " + fmtFixed1(cumSelfLostSup_) + ",\n";
  s += "    \"selfWorkersLost\": " + std::to_string(cumSelfWorkersLost_) + ",\n";
  s += "    \"selfBasesLost\": " + std::to_string(cumSelfBasesLost_) + ",\n";
  s += "    \"allyLostM\": " + std::to_string(cumAllyLostM_) + ",\n";
  s += "    \"allyLostG\": " + std::to_string(cumAllyLostG_) + ",\n";
  s += "    \"allyLostSup\": " + fmtFixed1(cumAllyLostSup_) + ",\n";
  s += "    \"enemyLostM\": " + std::to_string(cumEnemyLostM_) + ",\n";
  s += "    \"enemyLostG\": " + std::to_string(cumEnemyLostG_) + ",\n";
  s += "    \"enemyLostSup\": " + fmtFixed1(cumEnemyLostSup_) + ",\n";
  s += "    \"enemyWorkersLost\": " + std::to_string(cumEnemyWorkersLost_) + ",\n";
  s += "    \"enemyBasesLost\": " + std::to_string(cumEnemyBasesLost_) + ",\n";
  s += "    \"tradeRatio\": " + fmtFixed2(computeTradeRatio(totEnemyVal, totSelfVal)) + ",\n";
  s += "    \"teamTradeRatio\": " + fmtFixed2(computeTradeRatio(totEnemyVal, totSelfVal + totAllyVal)) + ",\n";
  s += "    \"majorBattles\": " + std::to_string(majorCount) + ",\n";
  s += "    \"totalBattles\": " + std::to_string(battles_.size()) + "\n";
  s += "  },\n";

  s += "  \"terrain\": \"" + reviewTerrain_ + "\",\n";
  s += "  \"players\": [\n";
  bool firstReview = true;
  const int columns = (BWAPI::Broodwar->mapWidth() + 3) / 4;
  for (auto& entry : reviewPlayers_)
  {
    auto& d = entry.second;
    if (auto player = BWAPI::Broodwar->getPlayer(entry.first))
    {
      // Read both sides of the ratio from the same per-type score counters.
      // Retain previously seen scores if a departing player's stats disappear.
      int kills = 0, deaths = 0;
      double killedValue = 0, deadValue = 0;
      for (const auto type : BWAPI::UnitTypes::allUnitTypes())
      {
        if (type.getID() >= BWAPI::UnitTypes::None.getID()) continue;
        const double value = type.mineralPrice() + 1.5 * type.gasPrice();
        if (value <= 0) continue;
        const int k = std::max(0, player->killedUnitCount(type));
        const int n = std::max(0, player->deadUnitCount(type));
        kills += k;
        deaths += n;
        killedValue += k * value;
        deadValue += n * value;
      }
      if (kills >= d.kills) { d.kills = kills; d.killedValue = killedValue; }
      if (deaths >= d.deaths) { d.deaths = deaths; d.deadValue = deadValue; }
    }
    if (!firstReview) s += ",\n";
    firstReview = false;
    s += "    {\"id\":" + std::to_string(entry.first) + ",\"side\":\"" + d.side +
         "\"," + identityFields(d) +
         ",\"kills\":" + std::to_string(d.kills) + ",\"deaths\":" + std::to_string(d.deaths) +
         ",\"killedValue\":" + fmtFixed1(d.killedValue) + ",\"deadValue\":" + fmtFixed1(d.deadValue) +
         ",\"lostM\":" + std::to_string(d.lostM) + ",\"lostG\":" + std::to_string(d.lostG) +
         ",\"workersLost\":" + std::to_string(d.workersLost) + ",\"basesLost\":" + std::to_string(d.basesLost) +
         ",\"peakArmy\":" + fmtFixed1(d.peakArmy) + ",\"visits\":[";
    bool firstCell = true;
    for (const auto& cell : d.visits)
    {
      if (columns <= 0) break;
      if (!firstCell) s += ",";
      firstCell = false;
      s += "[" + std::to_string(cell.first % columns * 4) + "," +
           std::to_string(cell.first / columns * 4) + "," + std::to_string(cell.second) + "]";
    }
    s += "]}";
  }
  s += "\n  ],\n";
  s += "  \"battles\": [\n";
  for (size_t i = 0; i < reportBattles.size(); ++i)
  {
    const BattleRecord& br = *reportBattles[i];
    const int tx = (br.events > 0) ? (static_cast<int>(br.sumX / br.events) / 32) : 0;
    const int ty = (br.events > 0) ? (static_cast<int>(br.sumY / br.events) / 32) : 0;
    const double sv = static_cast<double>(br.selfLostM) + static_cast<double>(br.selfLostG) * 1.5;
    const double av = static_cast<double>(br.allyLostM) + static_cast<double>(br.allyLostG) * 1.5;
    const double ev = static_cast<double>(br.enemyLostM) + static_cast<double>(br.enemyLostG) * 1.5;
    s += "    {\n";
    s += "      \"id\": " + std::to_string(br.id) + ",\n";
    s += "      \"major\": " + std::string(isMajorBattle(br) ? "true" : "false") + ",\n";
    s += "      \"startSec\": " + std::to_string(br.startSec) + ",\n";
    s += "      \"endSec\": " + std::to_string(br.endSec) + ",\n";
    s += "      \"clock\": \"" + fmtClock(br.startSec) + "-" + fmtClock(br.endSec) + "\",\n";
    s += "      \"zone\": \"" + jsonEsc(br.zone) + "\",\n";
    s += "      \"tile\": [" + std::to_string(tx) + ", " + std::to_string(ty) + "],\n";
    s += "      \"mode\": \"" + jsonEsc(br.mode) + "\",\n";
    s += "      \"order\": \"" + jsonEsc(br.order) + "\",\n";
    s += "      \"strikePhase\": \"" + jsonEsc(br.strikePhase) + "\",\n";
    s += "      \"deployment\": {\n";
    s += "        \"armyCenter\": "; appendTile(s, br.armyCenterTile); s += ",\n";
    s += "        \"strikeCenter\": "; appendTile(s, br.strikeCenterTile); s += ",\n";
    s += "        \"homeGuard\": "; appendTile(s, br.homeGuardTile); s += ",\n";
    s += "        \"strikeSupply\": " + fmtFixed1(br.strikeSupply) + ",\n";
    s += "        \"reserveSupply\": " + fmtFixed1(br.reserveSupply) + ",\n";
    s += "        \"initLocalSelfSup\": " + fmtFixed1(br.initLocalSelfSup) + ",\n";
    s += "        \"initLocalAllySup\": " + fmtFixed1(br.initLocalAllySup) + ",\n";
    s += "        \"initLocalEnemySup\": " + fmtFixed1(br.initLocalEnemySup) + ",\n";
    s += "        \"peakLocalSelfSup\": " + fmtFixed1(br.peakLocalSelfSup) + ",\n";
    s += "        \"peakLocalAllySup\": " + fmtFixed1(br.peakLocalAllySup) + ",\n";
    s += "        \"peakLocalEnemySup\": " + fmtFixed1(br.peakLocalEnemySup) + ",\n";
    s += "        \"selfComp\": "; appendIntMap(s, br.initSelfComp); s += ",\n";
    s += "        \"enemyComp\": "; appendIntMap(s, br.initEnemyComp); s += "\n";
    s += "      },\n";
    s += "      \"losses\": {\n";
    s += "        \"selfM\": " + std::to_string(br.selfLostM) + ",\n";
    s += "        \"selfG\": " + std::to_string(br.selfLostG) + ",\n";
    s += "        \"selfSup\": " + fmtFixed1(br.selfLostSup) + ",\n";
    s += "        \"selfWorkers\": " + std::to_string(br.selfWorkersLost) + ",\n";
    s += "        \"selfBases\": " + std::to_string(br.selfBasesLost) + ",\n";
    s += "        \"selfUnits\": "; appendIntMap(s, br.selfLostUnits); s += ",\n";
    s += "        \"allyM\": " + std::to_string(br.allyLostM) + ",\n";
    s += "        \"allyG\": " + std::to_string(br.allyLostG) + ",\n";
    s += "        \"allySup\": " + fmtFixed1(br.allyLostSup) + ",\n";
    s += "        \"enemyM\": " + std::to_string(br.enemyLostM) + ",\n";
    s += "        \"enemyG\": " + std::to_string(br.enemyLostG) + ",\n";
    s += "        \"enemySup\": " + fmtFixed1(br.enemyLostSup) + ",\n";
    s += "        \"enemyWorkers\": " + std::to_string(br.enemyWorkersLost) + ",\n";
    s += "        \"enemyBases\": " + std::to_string(br.enemyBasesLost) + ",\n";
    s += "        \"enemyUnits\": "; appendIntMap(s, br.enemyLostUnits); s += "\n";
    s += "      },\n";
    s += "      \"tradeRatio\": " + fmtFixed2(computeTradeRatio(ev, sv)) + ",\n";
    s += "      \"teamTradeRatio\": " + fmtFixed2(computeTradeRatio(ev, sv + av)) + "\n";
    s += "    }";
    if (i + 1 < reportBattles.size()) s += ",";
    s += "\n";
  }
  s += "  ],\n";

  s += "  \"timeline\": [\n";
  for (size_t i = 0; i < timeline_.size(); ++i)
  {
    const TimelinePoint& tp = timeline_[i];
    s += "    {\n";
    s += "      \"sec\": " + std::to_string(tp.sec) + ",\n";
    s += "      \"clock\": \"" + fmtClock(tp.sec) + "\",\n";
    s += "      \"minerals\": " + std::to_string(tp.minerals) + ",\n";
    s += "      \"gas\": " + std::to_string(tp.gas) + ",\n";
    s += "      \"supplyUsed\": " + std::to_string(tp.supplyUsed) + ",\n";
    s += "      \"supplyTotal\": " + std::to_string(tp.supplyTotal) + ",\n";
    s += "      \"workers\": " + std::to_string(tp.workers) + ",\n";
    s += "      \"mineralWorkers\": " + std::to_string(tp.mineralWorkers) + ",\n";
    s += "      \"gasWorkers\": " + std::to_string(tp.gasWorkers) + ",\n";
    s += "      \"bases\": " + std::to_string(tp.bases) + ",\n";
    s += "      \"refineries\": " + std::to_string(tp.refineries) + ",\n";
    s += "      \"mode\": \"" + jsonEsc(tp.mode) + "\",\n";
    s += "      \"order\": \"" + jsonEsc(tp.order) + "\",\n";
    s += "      \"strikePhase\": \"" + jsonEsc(tp.strikePhase) + "\",\n";
    s += "      \"armySupply\": " + fmtFixed1(tp.armySupply) + ",\n";
    s += "      \"strikeSupply\": " + fmtFixed1(tp.strikeSupply) + ",\n";
    s += "      \"reserveSupply\": " + fmtFixed1(tp.reserveSupply) + ",\n";
    s += "      \"armyCenter\": "; appendTile(s, tp.armyCenterTile); s += ",\n";
    s += "      \"homeGuard\": "; appendTile(s, tp.homeGuardTile); s += ",\n";
    s += "      \"cumSelfLostM\": " + std::to_string(tp.cumSelfLostM) + ",\n";
    s += "      \"cumSelfLostG\": " + std::to_string(tp.cumSelfLostG) + ",\n";
    s += "      \"cumEnemyLostM\": " + std::to_string(tp.cumEnemyLostM) + ",\n";
    s += "      \"cumEnemyLostG\": " + std::to_string(tp.cumEnemyLostG) + ",\n";
    s += "      \"baseWorkers\": [";
    for (size_t k = 0; k < tp.baseWorkers.size(); ++k)
    {
      if (k) s += ", ";
      s += std::to_string(tp.baseWorkers[k]);
    }
    s += "],\n";
    s += "      \"armyComp\": "; appendIntMap(s, tp.armyComp); s += "\n";
    s += "    }";
    if (i + 1 < timeline_.size()) s += ",";
    s += "\n";
  }
  s += "  ]\n";
  s += "}\n";

  const char* tmpPath = "bwapi-data/write/last-match-report.json.tmp";
  FILE* f = std::fopen(tmpPath, "wb");
  if (f)
  {
    std::fwrite(s.c_str(), 1, s.size(), f);
    std::fclose(f);
    MoveFileExA(tmpPath, kLastMatchReportPath, MOVEFILE_REPLACE_EXISTING);
  }
  if (isFinal)
  {
    CreateDirectoryA(kReportsDir, nullptr);
    const std::string archPath = std::string(kReportsDir) + "/match_" + fileTimestamp() + "_" +
                                 sanitizeFileToken(matchSelfName_) + ".json";
    FILE* af = std::fopen(archPath.c_str(), "wb");
    if (af)
    {
      std::fwrite(s.c_str(), 1, s.size(), af);
      std::fclose(af);
    }
  }
}

void Runtime::captureMatchParticipants()
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  matchSelfName_ = self->getName();
  matchSelfRace_ = raceToFull(self->getRace());
  matchSelfRaceShort_ = raceToShort(self->getRace());
  matchMapName_ = BWAPI::Broodwar->mapName();
  reviewPlayers_.clear();
  reviewTerrain_.clear();
  nextReviewFrame_ = 0;
  auto& me = reviewPlayers_[self->getID()];
  me.name = me.originalName = matchSelfName_;
  me.race = matchSelfRaceShort_;
  me.side = "self";
  battles_.clear();
  timeline_.clear();
  nextBattleId_ = 1;
  lastTimelineSec_ = 0;
  lastReportExportFrame_ = -100000;
  cumSelfLostM_ = 0;
  cumSelfLostG_ = 0;
  cumSelfWorkersLost_ = 0;
  cumSelfBasesLost_ = 0;
  cumSelfLostSup_ = 0.0;
  cumAllyLostM_ = 0;
  cumAllyLostG_ = 0;
  cumAllyLostSup_ = 0.0;
  cumEnemyLostM_ = 0;
  cumEnemyLostG_ = 0;
  cumEnemyWorkersLost_ = 0;
  cumEnemyBasesLost_ = 0;
  cumEnemyLostSup_ = 0.0;

  for (BWAPI::Player p : BWAPI::Broodwar->getPlayers())
  {
    if (!p || p == self || p->isObserver() || p->isNeutral()) continue;
    const bool ally = p->isAlly(self);
    const bool enemy = p->isEnemy(self);
    if (!ally && !enemy) continue;
    auto& review = reviewPlayers_[p->getID()];
    review.name = review.originalName = p->getName();
    review.race = raceToShort(p->getRace());
    review.side = ally ? "ally" : "enemy";
    review.computer = p->getType() == BWAPI::PlayerTypes::Computer;
  }
  if (std::any_of(reviewPlayers_.begin(), reviewPlayers_.end(),
                  [](const auto& entry) { return entry.second.computer; }))
    bwaiOpening_.begin();
}

bool Runtime::identifyBwai(int playerId, const std::string& message)
{
  auto it = reviewPlayers_.find(playerId);
  if (it == reviewPlayers_.end() || !it->second.computer) return false;
  auto& player = it->second;
  if (!player.aiIntro.empty()) return player.aiIntro == message;
  if (!bwaiOpening_.identify(player, message)) return false;
  logLine("BWAI " + player.originalName + " -> " + player.displayName() + " [" + player.aiIntro + "]");
  lastReportExportFrame_ = -100000; // Publish names on the next plan tick.
  return true;
}

void Runtime::readBwaiAnnouncements()
{
  for (int i = 0; i < bwai::Opening::lineCount; ++i)
  {
    std::string sender, message;
    if (!bwaiOpening_.readLine(i, sender, message)) continue;
    int id = -1;
    for (const auto& entry : reviewPlayers_)
    {
      if (entry.second.originalName != sender) continue;
      if (id >= 0) { id = -1; break; } // Ambiguous source. Never guess by race.
      id = entry.first;
    }
    if (id >= 0 && identifyBwai(id, message))
      bwaiOpening_.showName(i, reviewPlayers_.at(id));
  }
}

void Runtime::updateParticipantRaces()
{
  for (auto& entry : reviewPlayers_)
  {
    if (entry.second.race != "U") continue;
    BWAPI::Player p = BWAPI::Broodwar->getPlayer(entry.first);
    if (!p) continue;
    std::string r = raceToShort(p->getRace());
    if (r == "U")
    {
      for (auto& u : p->getUnits())
      {
        if (!u || !u->exists()) continue;
        const std::string ur = raceToShort(u->getType().getRace());
        if (ur != "U") { r = ur; break; }
      }
    }
    if (r != "U") entry.second.race = r;
  }
}

std::string Runtime::participantList(const char* side, std::string* races) const
{
  std::string out = "[";
  for (const auto& entry : reviewPlayers_)
  {
    const auto& player = entry.second;
    if (player.side != side) continue;
    if (races) *races += player.race;
    if (out.size() > 1) out += ",";
    out += "{\"id\":" + std::to_string(entry.first) + "," + identityFields(player) + "}";
  }
  return out + "]";
}

void Runtime::recordMatchResult(bool isWinner)
{
  matchRecorded_ = true;
  updateParticipantRaces();
  if (matchSelfName_.empty()) return;

  std::string myTeam, enemyTeam;
  const std::string allies = participantList("ally", &myTeam);
  const std::string enemies = participantList("enemy", &enemyTeam);
  if (enemyTeam.empty()) return;
  myTeam += matchSelfRaceShort_;
  const std::string category = (myTeam.size() == 1 && enemyTeam.size() == 1)
                                   ? "1v1"
                                   : ((myTeam.size() == 2 && enemyTeam.size() == 2) ? "2v2" : "skirmish");

  const std::string title = matchSelfName_ + "(" + matchSelfRace_ + ")";
  BWAPI::Player self = BWAPI::Broodwar->self();
  const int score = self ? (self->getUnitScore() + self->getBuildingScore() + self->getRazingScore()) : 0;
  const int durationSec = static_cast<int>(bb_.seconds);

  std::string line;
  line.reserve(512);
  line += "{";
  line += "\"timestamp\":\"" + jsonEsc(isoTimestamp()) + "\",";
  line += "\"playerId\":\"" + jsonEsc(matchSelfName_) + "\",";
  line += "\"selfRace\":\"" + jsonEsc(matchSelfRace_) + "\",";
  line += "\"selfRaceShort\":\"" + jsonEsc(matchSelfRaceShort_) + "\",";
  line += "\"title\":\"" + jsonEsc(title) + "\",";
  line += "\"map\":\"" + jsonEsc(matchMapName_) + "\",";
  line += "\"durationSec\":" + std::to_string(durationSec) + ",";
  line += "\"winner\":" + std::string(isWinner ? "true" : "false") + ",";
  line += "\"category\":\"" + category + "\",";
  line += "\"myTeam\":\"" + jsonEsc(myTeam) + "\",";
  line += "\"enemyTeam\":\"" + jsonEsc(enemyTeam) + "\",";
  line += "\"allies\":" + allies + ",";
  line += "\"enemies\":" + enemies + ",";
  line += "\"apmMode\":\"" + jsonEsc(apm_.mode()) + "\",";
  line += "\"score\":" + std::to_string(score);
  line += "}\n";

  FILE* f = std::fopen(kMatchHistoryPath, "ab");
  if (f)
  {
    std::fwrite(line.c_str(), 1, line.size(), f);
    std::fclose(f);
  }
  rebuildMatchRecordsJson();
  logLine("match recorded: " + title + " [" + category + "] " + myTeam + " vs " + enemyTeam +
          " -> " + (isWinner ? "WIN" : "LOSS"));
}

void Runtime::rebuildMatchRecordsJson()
{
  std::string raw;
  if (!readFileAll(kMatchHistoryPath, raw)) return;

  struct WL { int w; int l; WL() : w(0), l(0) {} };
  struct SkirmishRace { int w; int l; int pts; SkirmishRace() : w(0), l(0), pts(0) {} };
  struct IdStats
  {
    std::string playerId;
    std::string selfRace;
    std::string selfRaceShort;
    int soloW;
    int soloL;
    std::map<std::string, WL> soloMatchups;
    int teamW;
    int teamL;
    std::map<std::string, WL> teamMatchups;
    int skirW;
    int skirL;
    std::map<std::string, SkirmishRace> skirRaces;
    IdStats() : soloW(0), soloL(0), teamW(0), teamL(0), skirW(0), skirL(0) {}
  };

  std::map<std::string, IdStats> byTitle;
  size_t pos = 0;
  while (pos < raw.size())
  {
    size_t nl = raw.find('\n', pos);
    if (nl == std::string::npos) nl = raw.size();
    std::string line = trim(raw.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty()) continue;

    std::string err;
    Json row = Json::parse(line, &err);
    if (!row.isObject()) continue;
    const std::string title = row.get("title").asString();
    if (title.empty()) continue;

    IdStats& st = byTitle[title];
    if (st.playerId.empty())
    {
      st.playerId = row.get("playerId").asString();
      st.selfRace = row.get("selfRace").asString();
      st.selfRaceShort = row.get("selfRaceShort").asString();
      if (st.selfRaceShort.empty()) st.selfRaceShort = "T";
    }
    const bool win = row.get("winner").asBool(false);
    const std::string cat = row.get("category").asString();
    const Json& enemies = row.get("enemies");

    if (cat == "1v1")
    {
      if (win) ++st.soloW; else ++st.soloL;
      if (enemies.isArray() && enemies.size() > 0)
      {
        const std::string er = enemies.at(0).get("race").asString();
        if (er == "T" || er == "Z" || er == "P")
        {
          WL& m = st.soloMatchups[st.selfRaceShort + "v" + er];
          if (win) ++m.w; else ++m.l;
        }
      }
    }
    else if (cat == "2v2")
    {
      if (win) ++st.teamW; else ++st.teamL;
      if (enemies.isArray())
      {
        for (size_t i = 0; i < enemies.size(); ++i)
        {
          const std::string er = enemies.at(i).get("race").asString();
          if (er == "T" || er == "Z" || er == "P")
          {
            WL& m = st.teamMatchups[st.selfRaceShort + "v" + er];
            if (win) ++m.w; else ++m.l;
          }
        }
      }
    }
    else
    {
      if (win) ++st.skirW; else ++st.skirL;
      if (enemies.isArray())
      {
        for (size_t i = 0; i < enemies.size(); ++i)
        {
          const std::string er = enemies.at(i).get("race").asString();
          if (er == "T" || er == "Z" || er == "P")
          {
            SkirmishRace& sr = st.skirRaces[er];
            if (win) { ++sr.w; ++sr.pts; }
            else { ++sr.l; --sr.pts; }
          }
        }
      }
    }
  }

  std::string out;
  out.reserve(4096);
  out += "{\n  \"profiles\": [\n";
  size_t idx = 0;
  for (std::map<std::string, IdStats>::const_iterator it = byTitle.begin(); it != byTitle.end(); ++it, ++idx)
  {
    const IdStats& st = it->second;
    static const char* kRaces[3] = { "T", "Z", "P" };
    out += "    {\n";
    out += "      \"title\": \"" + jsonEsc(it->first) + "\",\n";
    out += "      \"playerId\": \"" + jsonEsc(st.playerId) + "\",\n";
    out += "      \"selfRace\": \"" + jsonEsc(st.selfRace) + "\",\n";
    out += "      \"selfRaceShort\": \"" + jsonEsc(st.selfRaceShort) + "\",\n";

    out += "      \"solo1v1\": { \"wins\": " + std::to_string(st.soloW) +
           ", \"losses\": " + std::to_string(st.soloL) + ", \"matchups\": { ";
    for (int r = 0; r < 3; ++r)
    {
      const std::string mk = st.selfRaceShort + "v" + kRaces[r];
      const std::map<std::string, WL>::const_iterator mit = st.soloMatchups.find(mk);
      const int mw = (mit == st.soloMatchups.end()) ? 0 : mit->second.w;
      const int ml = (mit == st.soloMatchups.end()) ? 0 : mit->second.l;
      if (r) out += ", ";
      out += "\"" + mk + "\": { \"wins\": " + std::to_string(mw) + ", \"losses\": " + std::to_string(ml) + " }";
    }
    out += " } },\n";

    out += "      \"team2v2\": { \"wins\": " + std::to_string(st.teamW) +
           ", \"losses\": " + std::to_string(st.teamL) + ", \"matchups\": { ";
    for (int r = 0; r < 3; ++r)
    {
      const std::string mk = st.selfRaceShort + "v" + kRaces[r];
      const std::map<std::string, WL>::const_iterator mit = st.teamMatchups.find(mk);
      const int mw = (mit == st.teamMatchups.end()) ? 0 : mit->second.w;
      const int ml = (mit == st.teamMatchups.end()) ? 0 : mit->second.l;
      if (r) out += ", ";
      out += "\"" + mk + "\": { \"wins\": " + std::to_string(mw) + ", \"losses\": " + std::to_string(ml) + " }";
    }
    out += " } },\n";

    out += "      \"skirmish\": { \"wins\": " + std::to_string(st.skirW) +
           ", \"losses\": " + std::to_string(st.skirL) + ", \"opponentRaces\": { ";
    for (int r = 0; r < 3; ++r)
    {
      const std::string rk = kRaces[r];
      const std::map<std::string, SkirmishRace>::const_iterator sit = st.skirRaces.find(rk);
      const int sw = (sit == st.skirRaces.end()) ? 0 : sit->second.w;
      const int sl = (sit == st.skirRaces.end()) ? 0 : sit->second.l;
      const int sp = (sit == st.skirRaces.end()) ? 0 : sit->second.pts;
      if (r) out += ", ";
      out += "\"" + rk + "\": { \"wins\": " + std::to_string(sw) +
             ", \"losses\": " + std::to_string(sl) +
             ", \"points\": " + std::to_string(sp) + " }";
    }
    out += " } }\n";

    out += (idx + 1 < byTitle.size()) ? "    },\n" : "    }\n";
  }
  out += "  ]\n}\n";

  const char* tmpPath = "bwapi-data/write/match-records.json.tmp";
  FILE* f = std::fopen(tmpPath, "wb");
  if (!f) return;
  std::fwrite(out.c_str(), 1, out.size(), f);
  std::fclose(f);
  MoveFileExA(tmpPath, kMatchRecordsPath, MOVEFILE_REPLACE_EXISTING);
}

// ---------------------------------------------------------------- Type helpers

BWAPI::UnitType Runtime::resolveUnitTypeSafe(const std::string& name) const
{
  if (name.empty()) return BWAPI::UnitTypes::Unknown;
  return BWAPI::UnitType::getType(name);
}

int Runtime::countOwn(BWAPI::UnitType type, bool includePending)
{
  if (!type.isValid() || type == BWAPI::UnitTypes::Unknown || type == BWAPI::UnitTypes::None) return 0;
  int n = includePending ? bb_.countAll(type) : bb_.countDone(type);
  if (raceStrategy_)
    n += raceStrategy_->countEquivalentUnits(bb_, type, includePending);
  if (includePending)
  {
    // Buildings dispatched to a worker but not yet started (the worker is still walking to the
    // site) do not exist as game units yet; count the reservations so no second worker is sent.
    for (size_t i = 0; i < pendingBuilds_.size(); ++i)
      if (pendingBuilds_[i].type == type) ++n;
  }
  return n;
}

// Computes total minerals & gas that must stay escrowed for builders already walking to their
// sites. StarCraft does not deduct a building's cost until the worker physically arrives and
// places the foundation, so spending those minerals in the meantime causes the arriving builder
// to cancel the structure silently (especially on distant expansions).
void Runtime::pendingBuildCost(int& outMinerals, int& outGas) const
{
  outMinerals = 0;
  outGas = 0;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self || pendingBuilds_.empty()) return;

  for (size_t i = 0; i < pendingBuilds_.size(); ++i)
  {
    const PendingBuild& pb = pendingBuilds_[i];
    if (!pb.type.isValid() || pb.type == BWAPI::UnitTypes::None || pb.type == BWAPI::UnitTypes::Unknown)
      continue;

    BWAPI::Unit w = nullptr;
    bool foundationPlaced = false;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (u->getID() == pb.workerId) w = u;
      if (!foundationPlaced && u->getType() == pb.type && !u->isCompleted() &&
          pb.tile.isValid() && u->getTilePosition() == pb.tile)
      {
        foundationPlaced = true;
      }
    }
    if (!w || foundationPlaced) continue;
    if (w->getType().isBuilding()) continue;
    BWAPI::Unit bu = w->getBuildUnit();
    if (bu && bu->exists()) continue;

    outMinerals += pb.type.mineralPrice();
    outGas += pb.type.gasPrice();
  }
}

int Runtime::refineryWorkerCap(BWAPI::Unit ref, double basePerGas) const
{
  const int cap = std::max(1, std::min(static_cast<int>(basePerGas + 0.5), 3));
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (self && self->getRace() == BWAPI::Races::Terran &&
      basePerGas >= 2.5 && ref && ref->exists() && bb_.selfBase.isValid())
  {
    const BWAPI::TilePosition rtTile = ref->getTilePosition();
    if (rtTile.isValid() && tileDist(rtTile, bb_.selfBase) <= 15.5)
    {
      const int mw = BWAPI::Broodwar->mapWidth();
      const int mh = BWAPI::Broodwar->mapHeight();
      const int dl = BWAPI::Broodwar->getGroundHeight(bb_.selfBase.x + 1, bb_.selfBase.y + 1) / 2;
      const int gl0 = BWAPI::Broodwar->getGroundHeight(rtTile.x, rtTile.y) / 2;
      const int cx = std::min(mw - 1, rtTile.x + 2);
      const int cy = std::min(mh - 1, rtTile.y + 1);
      const int glc = BWAPI::Broodwar->getGroundHeight(cx, cy) / 2;
      if (gl0 == dl || glc == dl) return 4;
    }
  }
  return cap;
}

int Runtime::effectiveGasWorkerCap(int activeRefineries, double perGas) const
{
  if (activeRefineries <= 0 || perGas <= 0.0) return 0;
  int raw = static_cast<int>(perGas * static_cast<double>(activeRefineries) + 0.5);
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (self && self->getRace() == BWAPI::Races::Terran && perGas >= 2.5)
  {
    int sum = 0;
    int counted = 0;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->getType().isRefinery() || !u->isCompleted()) continue;
      if (bb_.gas >= 200 && u->getResources() <= 0) continue;
      sum += refineryWorkerCap(u, perGas);
      if (++counted >= activeRefineries) break;
    }
    if (sum > 0) raw = sum;
  }
  if (bb_.mineralWorkers < 5 && bb_.gas >= 100) return 0;
  if (bb_.gas >= 650 && bb_.minerals < 200) return 0;
  if (bb_.gas >= 500 && bb_.gas > bb_.minerals + 350 && bb_.mineralWorkers < 14)
    return (bb_.mineralWorkers < 8) ? 0 : std::min(raw, 1);
  if (bb_.mineralWorkers < 7 && bb_.gas >= 150)
    return std::min(raw, 1);
  return raw;
}

bool Runtime::footprintHasCreep(const BWAPI::TilePosition& tile, BWAPI::UnitType type) const
{
  if (!tile.isValid() || !type.isValid() || type.requiresCreep() || type.isRefinery())
    return false;
  const int w = type.tileWidth();
  const int h = type.tileHeight();
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  if (tile.x < 0 || tile.y < 0 || tile.x + w > mw || tile.y + h > mh) return false;
  for (int dy = 0; dy < h; ++dy)
  {
    for (int dx = 0; dx < w; ++dx)
    {
      if (BWAPI::Broodwar->hasCreep(tile.x + dx, tile.y + dy)) return true;
    }
  }
  return false;
}

// Strict placement check: bounds, buildable terrain, canBuildHere (resources / existing
// buildings / creep) and an explicit scan for ANY ground unit standing on a footprint tile.
// For a refinery the vespene geyser unit itself is allowed on the footprint.
bool Runtime::isFootprintFree(const BWAPI::TilePosition& tile, BWAPI::UnitType type, bool isRefinery) const
{
  if (!tile.isValid() || !type.isValid()) return false;
  const int w = type.tileWidth();
  const int h = type.tileHeight();
  if (w <= 0 || h <= 0) return false;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  if (isRefinery)
  {
    if (tile.x < 0 || tile.y < 0 || tile.x + w > mw || tile.y + h > mh) return false;
    if (BWAPI::Broodwar->isVisible(tile))
      return BWAPI::Broodwar->canBuildHere(tile, type, nullptr, false);
    bool matchesStaticGeyser = false;
    for (auto& g : BWAPI::Broodwar->getStaticGeysers())
    {
      if (!g) continue;
      const BWAPI::TilePosition gt = (g->exists() && g->getTilePosition().isValid())
        ? g->getTilePosition() : g->getInitialTilePosition();
      if (gt == tile) { matchesStaticGeyser = true; break; }
    }
    if (!matchesStaticGeyser) return false;
    for (auto& u : BWAPI::Broodwar->getUnitsOnTile(tile))
    {
      if (u && u->exists() && u->getType().isRefinery()) return false;
    }
    return true;
  }
  if (tile.x < 1 || tile.y < 1 || tile.x + w >= mw || tile.y + h >= mh) return false;
  if (!BWAPI::Broodwar->canBuildHere(tile, type, nullptr, false)) return false;
  bool geyserFound = false;
  for (int dy = 0; dy < h; ++dy)
  {
    for (int dx = 0; dx < w; ++dx)
    {
      const BWAPI::TilePosition t(tile.x + dx, tile.y + dy);
      bool hasGeyser = false;
      const BWAPI::Unitset us = BWAPI::Broodwar->getUnitsOnTile(t);
      for (auto& u : us)
      {
        if (!u || !u->exists()) continue;
        const BWAPI::UnitType ut = u->getType();
        if (ut.isFlyer()) continue;
        if (isRefinery && ut == BWAPI::UnitTypes::Resource_Vespene_Geyser) { hasGeyser = true; continue; }
        return false;  // building, mineral field, worker, any ground unit blocks the tile
      }
      if (hasGeyser) geyserFound = true;
      if (!(isRefinery && hasGeyser) && !BWAPI::Broodwar->isBuildable(t, false)) return false;
      if (!type.requiresCreep() && BWAPI::Broodwar->hasCreep(t)) return false;
    }
  }
  if (isRefinery && !geyserFound) return false;
  return true;
}

bool Runtime::prereqsMet(BWAPI::UnitType type)
{
  if (!type.isValid() || type == BWAPI::UnitTypes::Unknown) return false;

  const std::map<BWAPI::UnitType, int>& req = type.requiredUnits();
  for (std::map<BWAPI::UnitType, int>::const_iterator it = req.begin(); it != req.end(); ++it)
  {
    if (it->first == BWAPI::UnitTypes::None || !it->first.isValid()) continue;
    int have = bb_.countDone(it->first);
    if (raceStrategy_)
      have += raceStrategy_->countEquivalentUnits(bb_, it->first, false);
    if (have < it->second) return false;
  }
  const BWAPI::TechType rt = type.requiredTech();
  if (rt != BWAPI::TechTypes::None && rt != BWAPI::TechTypes::Unknown && !bb_.hasTech(rt)) return false;
  return true;
}

bool Runtime::hasProducerFor(BWAPI::UnitType type)
{
  if (raceStrategy_ && raceStrategy_->isSpecialTrainType(type))
    return raceStrategy_->hasIdleSpecialProducer(*this, type);
  const BWAPI::UnitType producer = type.whatBuilds().first;
  if (!producer.isValid() || producer == BWAPI::UnitTypes::Unknown || producer == BWAPI::UnitTypes::None) return false;
  return bb_.countDone(producer) > 0;
}

// True if at least one completed producer of `type` is currently idle (not training / constructing).
// Delegates race-specific training (Zerg Larva/morphs, Protoss Archon merges) to raceStrategy_.
bool Runtime::hasIdleProducerFor(BWAPI::UnitType type)
{
  if (raceStrategy_ && raceStrategy_->isSpecialTrainType(type))
    return raceStrategy_->hasIdleSpecialProducer(*this, type);
  const std::pair<BWAPI::UnitType, int> wb = type.whatBuilds();
  const BWAPI::UnitType producer = wb.first;
  const int needCount = wb.second > 0 ? wb.second : 1;
  if (!producer.isValid() || producer == BWAPI::UnitTypes::Unknown || producer == BWAPI::UnitTypes::None) return false;
  if (bb_.countDone(producer) < needCount) return false;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  BWAPI::UnitType requiredAddon = BWAPI::UnitTypes::None;
  const std::map<BWAPI::UnitType, int>& reqs = type.requiredUnits();
  for (std::map<BWAPI::UnitType, int>::const_iterator it = reqs.begin(); it != reqs.end(); ++it)
  {
    if (it->first.isValid() && it->first.isAddon() && it->first.whatBuilds().first == producer)
    {
      requiredAddon = it->first;
      break;
    }
  }
  int ready = 0;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    if (u->getType() != producer || !u->isCompleted()) continue;
    if (producer.requiresPsi() && !u->isPowered()) continue;
    if (u->isTraining() || u->isConstructing()) continue;
    if (requiredAddon != BWAPI::UnitTypes::None)
    {
      BWAPI::Unit addon = u->getAddon();
      if (!addon || !addon->exists() || !addon->isCompleted() || addon->getType() != requiredAddon)
        continue;
    }
    ++ready;
    if (ready >= needCount) return true;
  }
  return false;
}

bool Runtime::hasIdleResearchBuilding(BWAPI::UnitType producer) const
{
  if (!producer.isValid() || producer == BWAPI::UnitTypes::Unknown || producer == BWAPI::UnitTypes::None)
    return false;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    if (u->getType() != producer || !u->isCompleted()) continue;
    if (producer.requiresPsi() && !u->isPowered()) continue;
    if (u->isIdle() && !u->isResearching() && !u->isUpgrading()) return true;
  }
  return false;
}

bool Runtime::canBuildStructure(BWAPI::UnitType type)
{
  if (!type.isValid() || type == BWAPI::UnitTypes::Unknown) return false;
  if (!type.isBuilding()) return false;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  if (raceStrategy_ && raceStrategy_->isSpecialBuildType(type))
    return raceStrategy_->canBuildSpecial(*this, type) && prereqsMet(type);
  const BWAPI::UnitType worker = self->getRace().getWorker();
  if (type.whatBuilds().first != worker) return false;
  if (bb_.countDone(worker) <= 0) return false;
  return prereqsMet(type);
}
// ---------------------------------------------------------------- Expressions & conditions

double Runtime::evalExpr(const Json& e, double def) const
{
  if (e.isNumber()) return e.asNumber();
  if (e.isObject())
  {
    const double w = clampWeight(profile_.get(e.get("weight").asString()));
    const double mn = e.get("min").asNumber(0.0);
    const double mx = e.get("max").asNumber(0.0);
    const double v = mn + (mx - mn) * w / 100.0;
    return std::floor(v + 0.5);
  }
  return def;
}

bool Runtime::evalCond(const Json& n)
{
  if (!n.isObject())
  {
    warnOnce("cond:nonobject", "condition node is not an object");
    return false;
  }
  const std::string& t = n.get("type").asString();
  BWAPI::Player self = BWAPI::Broodwar->self();

  if (t == "always") return true;
  if (t == "all")
  {
    const Json& cs = n.get("conds");
    for (size_t i = 0; i < cs.size(); ++i)
      if (!evalCond(cs.at(i))) return false;
    return true;
  }
  if (t == "any")
  {
    const Json& cs = n.get("conds");
    for (size_t i = 0; i < cs.size(); ++i)
      if (evalCond(cs.at(i))) return true;
    return false;
  }
  if (t == "not") return !evalCond(n.get("cond"));
  if (t == "mineralsAtLeast") return bb_.minerals >= evalExpr(n.get("value"), 0.0);
  if (t == "gasAtLeast") return bb_.gas >= evalExpr(n.get("value"), 0.0);
  if (t == "supplyLeftAtMost") return bb_.supplyLeft <= n.get("value").asNumber(0.0);
  if (t == "supplyUsedAtLeast") return bb_.supplyUsed >= evalExpr(n.get("value"), 0.0);
  if (t == "workersAtLeast") return bb_.workers >= evalExpr(n.get("value"), 0.0);
  if (t == "operationalBasesAtLeast")
  {
    const double needBases = evalExpr(n.get("count"), 1.0);
    const int minW = static_cast<int>((n.has("minWorkers") ? n.get("minWorkers").asNumber(10.0) : 10.0) + 0.5);
    int active = 0;
    for (size_t i = 0; i < bb_.baseWorkerCounts.size(); ++i)
      if (bb_.baseWorkerCounts[i] >= minW) ++active;
    return static_cast<double>(active) >= needBases;
  }
  if (t == "armySupplyAtLeast") return bb_.armySupply >= evalExpr(n.get("value"), 0.0);
  if (t == "ownCountAtLeast")
  {
    const BWAPI::UnitType ut = resolveUnitTypeSafe(n.get("unit").asString());
    if (ut == BWAPI::UnitTypes::Unknown || ut == BWAPI::UnitTypes::None)
    {
      warnOnce("cond:unit:" + n.get("unit").asString(), "unknown unit type in ownCountAtLeast: " + n.get("unit").asString());
      return false;
    }
    const bool inc = n.has("includePending") ? n.get("includePending").asBool(true) : true;
    return static_cast<double>(countOwn(ut, inc)) >= evalExpr(n.get("value"), 0.0);
  }
  if (t == "hasTech")
  {
    const bool pending = n.get("includePending").asBool(false);
    const std::string& name = n.get("tech").asString();
    const BWAPI::TechType tech = BWAPI::TechType::getType(name);
    if (tech != BWAPI::TechTypes::Unknown && tech != BWAPI::TechTypes::None)
      return bb_.hasTech(tech) || (pending && bb_.isResearchingTech(tech));
    const BWAPI::UpgradeType upg = BWAPI::UpgradeType::getType(name);
    if (upg != BWAPI::UpgradeTypes::Unknown && upg != BWAPI::UpgradeTypes::None)
      return bb_.hasUpgrade(upg) || (pending && bb_.isUpgradingUpgrade(upg));
    warnOnce("cond:tech:" + name, "unknown tech/upgrade in hasTech: " + name);
    return false;
  }
  if (t == "modeIs") return bb_.mode == n.get("mode").asString();
  if (t == "varAtLeast")
  {
    const std::string& name = n.get("name").asString();
    const std::map<std::string, Json>::const_iterator it = bb_.vars.find(name);
    const double v = (it != bb_.vars.end() && it->second.isNumber()) ? it->second.asNumber() : 0.0;
    return v >= n.get("value").asNumber(0.0);
  }
  if (t == "varEquals")
  {
    const std::string& name = n.get("name").asString();
    const std::map<std::string, Json>::const_iterator it = bb_.vars.find(name);
    if (it == bb_.vars.end()) return false;
    return scalarEquals(it->second, n.get("value"));
  }
  if (t == "baseUnderAttack")
  {
    const std::string& who = n.get("who").asString();
    const double within = n.has("withinSeconds") ? n.get("withinSeconds").asNumber(5.0) : 5.0;
    if (who == "ally")
    {
      if ((bb_.seconds - bb_.lastDamagedAlly) <= within) return true;
      return bb_.allyExists &&
             BWAPI::Broodwar->getFrameCount() < allyRescueUntilFrame_ &&
             allyRescuePos_.isValid();
    }
    return (bb_.seconds - bb_.lastDamagedSelf) <= within;
  }
  if (t == "threatAtLeast") return bb_.threatLevel >= n.get("level").asInt(1);
  if (t == "enemyArmySupplyAtLeast") return bb_.enemyArmySupplyVisible >= n.get("value").asNumber(0.0);
  if (t == "enemyAirSupplyAtLeast") return std::max(bb_.enemyAirSupplyVisible, bb_.enemyAirSupplyPeak) >= n.get("value").asNumber(0.0);
  if (t == "enemyRaceIs")
  {
    const std::string& race = n.get("race").asString();
    if (race == "Terran") return bb_.enemyHasTerran;
    if (race == "Protoss") return bb_.enemyHasProtoss;
    if (race == "Zerg") return bb_.enemyHasZerg;
    return false;
  }
  if (t == "gameSecondsAtLeast") return bb_.seconds >= n.get("value").asNumber(0.0);
  if (t == "playerOrderIs") return bb_.playerOrder == n.get("value").asString();

  warnOnce("cond:" + t, "unknown condition block: " + t);
  return false;
}

// ---------------------------------------------------------------- Decision tree

bool Runtime::runDecisionList(const Json& list, const std::string& path)
{
  bool anyHit = false;
  for (size_t i = 0; i < list.size(); ++i)
  {
    if (runDecision(list.at(i), path + "." + itos(i))) anyHit = true;
  }
  return anyHit;
}

bool Runtime::runDecision(const Json& n, const std::string& path)
{
  if (!n.isObject()) return false;
  const std::string& t = n.get("type").asString();

  if (t == "priority")
  {
    const Json& ch = n.get("children");
    for (size_t i = 0; i < ch.size(); ++i)
    {
      if (runDecision(ch.at(i), path + "." + itos(i))) return true;
    }
    return false;
  }
  if (t == "if")
  {
    if (evalCond(n.get("cond")))
    {
      runDecisionList(n.get("then"), path + ".t");
      return true;
    }
    if (n.has("else"))
    {
      runDecisionList(n.get("else"), path + ".e");
      return true;
    }
    return false;
  }
  if (t == "seq")
  {
    runDecisionList(n.get("children"), path + ".s");
    return true;
  }
  if (t == "every")
  {
    int f = n.get("frames").asInt(12);
    if (f < 1) f = 1;
    if (bb_.frame % f != 0) return false;
    runDecisionList(n.get("children"), path + ".ev");
    return true;
  }
  if (t == "cooldown")
  {
    double secs = n.get("seconds").asNumber(1.0);
    if (secs <= 0.0) secs = 0.001;
    const std::map<std::string, double>::iterator it = nodeLastRun_.find(path);
    if (it == nodeLastRun_.end() || bb_.seconds - it->second >= secs)
    {
      nodeLastRun_[path] = bb_.seconds;
      runDecisionList(n.get("children"), path + ".cd");
      return true;
    }
    return false;
  }
  if (t == "setMode")
  {
    const std::string& m = n.get("mode").asString();
    if (!m.empty() && m != bb_.mode)
    {
      bb_.mode = m;
      logLine("mode -> " + m + " at t=" + std::to_string(static_cast<int>(bb_.seconds)));
    }
    return true;
  }
  if (t == "setVar")
  {
    const std::string& name = n.get("name").asString();
    if (!name.empty()) bb_.vars[name] = n.get("value");
    return true;
  }
  if (t == "order")
  {
    const std::string kind = n.get("kind").isString() ? n.get("kind").asString() : std::string("none");
    const std::string target = n.get("target").isString() ? n.get("target").asString() : std::string();
    const double minA = n.has("minArmySupply") ? evalExpr(n.get("minArmySupply"), 0.0) : 0.0;
    const bool changed = (kind != bb_.order.kind) || (target != bb_.order.target) ||
                         (std::fabs(minA - bb_.order.minArmySupply) > 0.001);
    bb_.order.kind = kind;
    bb_.order.target = target;
    bb_.order.minArmySupply = minA;
    bb_.order.issuedAt = bb_.seconds;
    if (changed)
    {
      // New order: forget the previous attack sweep state.
      attackSweepValid_ = false;
      attackSearching_ = false;
      attackVisited_.clear();
      attackSweepSetFrame_ = -100000;
      std::string msg = "order -> " + kind;
      if (!target.empty()) msg += " @" + target;
      if (minA > 0.0) msg += " (minArmy=" + std::to_string(static_cast<int>(minA)) + ")";
      if (kind == "attack" || kind == "defend" || kind == "assist")
      {
        msg += " selfBase=(" + std::to_string(bb_.selfBase.x) + "," + std::to_string(bb_.selfBase.y) + ") enemyBase=(" +
               std::to_string(bb_.enemyBase.x) + "," + std::to_string(bb_.enemyBase.y) + ")";
        if (bb_.allyExists)
          msg += " allyBase=(" + std::to_string(bb_.allyBase.x) + "," + std::to_string(bb_.allyBase.y) + ")";
      }
      logLine(msg);
    }
    return true;
  }

  warnOnce("dec:" + t, "unknown decision block: " + t);
  return false;
}

// ---------------------------------------------------------------- Production tree

// Channel-aware production evaluation: the tree is scanned in priority order and fills the
// first unsatisfied demand of EVERY channel independently (train / build / expand / research /
// worker). A channel that already got a demand keeps it; later leaves of the same channel in
// the tree are ignored, so tree order still defines per-channel priority.
bool Runtime::evalProdList(const Json& list, const std::string& path, DemandSet& out)
{
  bool any = false;
  for (size_t i = 0; i < list.size(); ++i)
  {
    if (evalProd(list.at(i), path + "." + itos(i), out)) any = true;
  }
  return any;
}

bool Runtime::evalProd(const Json& n, const std::string& path, DemandSet& out)
{
  if (!n.isObject()) return false;
  const std::string& t = n.get("type").asString();

  if (t == "priority")
  {
    bool any = false;
    const Json& ch = n.get("children");
    for (size_t i = 0; i < ch.size(); ++i)
    {
      if (evalProd(ch.at(i), path + "." + itos(i), out)) any = true;
    }
    return any;
  }
  if (t == "if")
  {
    if (evalCond(n.get("cond")))
      return n.has("then") ? evalProdList(n.get("then"), path + ".t", out) : false;
    return n.has("else") ? evalProdList(n.get("else"), path + ".e", out) : false;
  }
  if (t == "every")
  {
    int f = n.get("frames").asInt(12);
    if (f < 1) f = 1;
    if (bb_.frame % f != 0) return false;
    return evalProdList(n.get("children"), path + ".ev", out);
  }
  if (t == "cooldown")
  {
    double secs = n.get("seconds").asNumber(1.0);
    if (secs <= 0.0) secs = 0.001;
    const std::map<std::string, double>::iterator it = nodeLastRun_.find(path);
    if (it == nodeLastRun_.end() || bb_.seconds - it->second >= secs)
    {
      nodeLastRun_[path] = bb_.seconds;
      return evalProdList(n.get("children"), path + ".cd", out);
    }
    return false;
  }

  // Leaf nodes: optional gate first.
  if (n.has("when"))
  {
    if (!evalCond(n.get("when"))) return false;
  }

  // ensureGas can emit BOTH ChBuild (build next refinery) and ChWorker (assign workers to
  // already-completed refineries) in parallel, so building Refinery #2 never stalls gas mining.
  if (t == "ensureGas")
  {
    BWAPI::Player self = BWAPI::Broodwar->self();
    if (!self) return false;
    const BWAPI::UnitType rt = self->getRace().getRefinery();
    if (!rt.isValid() || rt == BWAPI::UnitTypes::Unknown) return false;
    const double target = n.has("refineries") ? evalExpr(n.get("refineries"), 1.0) : 1.0;
    double dynTarget = target;
    if (bb_.localGeysers > static_cast<int>(dynTarget) &&
        bb_.workers >= 20 && bb_.mineralWorkers >= 14)
    {
      const int maxByWorkers = bb_.workers / 8 +
        ((bb_.minerals >= 350 && bb_.gas < 250) ? 1 : 0);
      const int richCap = (std::min)(bb_.localGeysers, 8);
      const int desired = (std::min)(richCap, maxByWorkers);
      if (static_cast<double>(desired) > dynTarget)
        dynTarget = static_cast<double>(desired);
    }
    const double perGas = n.has("workers") ? n.get("workers").asNumber(3.0) : 3.0;
    const int total = countOwn(rt, true);
    const int done = countOwn(rt, false);
    bool any = false;
    if (static_cast<double>(total) < dynTarget && !out.filled[ChBuild] &&
        !isBuildLabelCoolingDown("ensureGas") && canBuildStructure(rt))
    {
      Demand bd;
      bd.kind = DemandKind::BuildStructure;
      bd.unit = rt;
      bd.placement = BuildPlacement::Geyser;
      bd.label = "ensureGas";
      out.slots[ChBuild] = bd;
      out.filled[ChBuild] = true;
      any = true;
    }
    if (done >= 1 && perGas > 0.0 && !out.filled[ChWorker])
    {
      int activeRef = 0;
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isRefinery() || !u->isCompleted()) continue;
        if (bb_.gas >= 200 && u->getResources() <= 0) continue;
        ++activeRef;
      }
      const int needed = effectiveGasWorkerCap(activeRef, perGas);
      if (activeRef >= 1 && bb_.gasWorkers < needed && (bb_.mineralWorkers >= 6 || bb_.gas < 80))
      {
        Demand wd;
        wd.kind = DemandKind::AssignGas;
        wd.a = perGas;
        wd.label = "ensureGas:assign";
        out.slots[ChWorker] = wd;
        out.filled[ChWorker] = true;
        any = true;
      }
    }
    if (!any && total >= 1 && done == 0 && bb_.gasWorkers == 0)
    {
      logOnce("gas:nodone", "diag: ensureGas sees total=" + std::to_string(total) +
                            " done=" + std::to_string(done) + " target=" + std::to_string(static_cast<int>(target)));
    }
    return any;
  }

  Demand d;
  if (!evalLeaf(n, d)) return false;
  // A build demand that just failed to place is skipped briefly so the other build items
  // queued behind it in the same channel can still proceed.
  if (d.kind == DemandKind::BuildStructure && isBuildLabelCoolingDown(d.label)) return false;
  const int ch = channelOfDemand(d);
  if (ch < 0 || ch >= ChCount || out.filled[ch]) return false;
  out.slots[ch] = d;
  out.filled[ch] = true;
  return true;
}

bool Runtime::evalLeaf(const Json& n, Demand& out)
{
  const std::string& t = n.get("type").asString();
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;

  if (t == "ensureSupply")
  {
    if (bb_.supplyTotal >= 200.0) return false;  // already at 200/200 supply cap
    const double buffer = n.has("buffer") ? n.get("buffer").asNumber(2.0) : 2.0;
    const BWAPI::UnitType provider = self->getRace().getSupplyProvider();
    if (!provider.isValid() || provider == BWAPI::UnitTypes::Unknown) return false;
    if (static_cast<double>(bb_.supplyLeft) > buffer) return false;
    const int inProgress = countOwn(provider, true) - countOwn(provider, false);
    const int maxInProgress = raceStrategy_ ? raceStrategy_->maxConcurrentSupplyProviders(*this) : 1;
    if (inProgress >= maxInProgress) return false;
    out = Demand();
    out.unit = provider;
    out.placement = BuildPlacement::NearBase;
    out.label = "ensureSupply";
    if (provider.isBuilding())
    {
      if (!canBuildStructure(provider)) return false;
      out.kind = DemandKind::BuildStructure;
    }
    else
    {
      if (!hasProducerFor(provider)) return false;
      out.kind = DemandKind::TrainUnit;
    }
    return true;
  }

  if (t == "trainWorker")
  {
    // Leave a 0.5s (12 frames) breathing gap between worker trains so production / reserves stay responsive.
    if (bb_.frame - lastWorkerTrainFrame_ < 12) return false;
    if (raceStrategy_ && !raceStrategy_->allowWorkerTrain(*this)) return false;
    double target = evalExpr(n.get("target"), 0.0);
    // target <= 0 enables dynamic base-saturation mode: 2 workers per live mineral patch +
    // 3 workers per geyser around all own completed bases (also caps oversaturated fixed targets).
    if (target <= 0.0)
      target = static_cast<double>(bb_.optimalWorkers);
    else if (bb_.optimalWorkers > 0 && target > static_cast<double>(bb_.optimalWorkers))
      target = static_cast<double>(bb_.optimalWorkers);
    const BWAPI::UnitType wt = self->getRace().getWorker();
    if (!wt.isValid() || wt == BWAPI::UnitTypes::Unknown) return false;
    if (static_cast<double>(countOwn(wt, true)) >= target) return false;
    if (!hasIdleProducerFor(wt) || !prereqsMet(wt)) return false;
    out = Demand();
    out.kind = DemandKind::TrainUnit;
    out.unit = wt;
    out.label = "trainWorker";
    return true;
  }

  if (t == "trainUnit")
  {
    const BWAPI::UnitType ut = resolveUnitTypeSafe(n.get("unit").asString());
    if (ut == BWAPI::UnitTypes::Unknown || ut == BWAPI::UnitTypes::None)
    {
      warnOnce("prod:unit:" + n.get("unit").asString(), "unknown unit type in trainUnit: " + n.get("unit").asString());
      return false;
    }
    const double target = evalExpr(n.get("count"), 0.0);
    if (static_cast<double>(countOwn(ut, true)) >= target) return false;
    if (!hasIdleProducerFor(ut) || !prereqsMet(ut)) return false;
    // During an early defense rush (<8 supply), do not let an expensive unit block Marines when minerals are very low.
    if (bb_.mode == "defend" && bb_.armySupply < 8.0 &&
        ut.mineralPrice() >= 150 && bb_.minerals < 100)
      return false;
    if (self->getRace() == BWAPI::Races::Terran)
    {
      int pendM = 0, pendG = 0;
      pendingBuildCost(pendM, pendG);
      const int effM = std::max(0, bb_.minerals - pendM);
      const int effG = std::max(0, bb_.gas - pendG);
      const int freeSup = self->supplyTotal() - self->supplyUsed();
      if (ut.supplyRequired() > 0 && ut.supplyRequired() > freeSup && freeSup >= 2)
        return false;
      // Fall through when short on gas, or when an expensive specialist (>=250m like Valkyrie/BC)
      // cannot be afforded yet. When we already have gas for a Siege Tank or Goliath, hold ChTrain
      // so Marines/Vultures do not drain minerals back to 0.
      if ((ut.gasPrice() > 0 && effG < ut.gasPrice()) ||
          (ut.mineralPrice() >= 250 && effM < ut.mineralPrice()))
      {
        return false;
      }
    }
    out = Demand();
    out.kind = DemandKind::TrainUnit;
    out.unit = ut;
    out.label = "trainUnit:" + ut.getName();
    return true;
  }

  if (t == "buildBuilding")
  {
    const BWAPI::UnitType bt = resolveUnitTypeSafe(n.get("building").asString());
    if (bt == BWAPI::UnitTypes::Unknown || bt == BWAPI::UnitTypes::None)
    {
      warnOnce("prod:building:" + n.get("building").asString(), "unknown building type in buildBuilding: " + n.get("building").asString());
      return false;
    }
    const double count = n.has("count") ? evalExpr(n.get("count"), 1.0) : 1.0;
    if (static_cast<double>(countOwn(bt, true)) >= count) return false;
    // Skip only this leaf while the natural powers up, so tech can still progress.
    if (bt == BWAPI::UnitTypes::Protoss_Gateway && plan_.get("meta").get("name").asString() == "coop_protoss" &&
        countOwn(bt, true) == 4 && protossDefense::waitingForCannons(*this)) return false;
    if (!canBuildStructure(bt)) return false;
    out = Demand();
    out.kind = DemandKind::BuildStructure;
    out.unit = bt;
    out.placement = BuildPlacement::NearBase;
    out.label = "buildBuilding:" + bt.getName();
    return true;
  }

  if (t == "ensureGas")
  {
    const BWAPI::UnitType rt = self->getRace().getRefinery();
    if (!rt.isValid() || rt == BWAPI::UnitTypes::Unknown) return false;
    const double target = n.has("refineries") ? evalExpr(n.get("refineries"), 1.0) : 1.0;
    double dynTarget = target;
    if (bb_.localGeysers > static_cast<int>(dynTarget) &&
        bb_.workers >= 20 && bb_.mineralWorkers >= 14)
    {
      const int maxByWorkers = bb_.workers / 8 +
        ((bb_.minerals >= 350 && bb_.gas < 250) ? 1 : 0);
      const int richCap = (std::min)(bb_.localGeysers, 8);
      const int desired = (std::min)(richCap, maxByWorkers);
      if (static_cast<double>(desired) > dynTarget)
        dynTarget = static_cast<double>(desired);
    }
    const double perGas = n.has("workers") ? n.get("workers").asNumber(3.0) : 3.0;
    const int total = countOwn(rt, true);
    const int done = countOwn(rt, false);
    if (static_cast<double>(total) < dynTarget && !isBuildLabelCoolingDown("ensureGas"))
    {
      if (!canBuildStructure(rt)) return false;
      out = Demand();
      out.kind = DemandKind::BuildStructure;
      out.unit = rt;
      out.placement = BuildPlacement::Geyser;
      out.label = "ensureGas";
      return true;
    }
    if (done >= 1 && perGas > 0.0)
    {
      int activeRef = 0;
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->getType().isRefinery() || !u->isCompleted()) continue;
        if (bb_.gas >= 200 && u->getResources() <= 0) continue;
        ++activeRef;
      }
      const int gasWorkers = bb_.gasWorkers;
      const int needed = effectiveGasWorkerCap(activeRef, perGas);
      if (activeRef >= 1 && gasWorkers < needed && (bb_.mineralWorkers >= 6 || bb_.gas < 80))
      {
        out = Demand();
        out.kind = DemandKind::AssignGas;
        out.a = perGas;
        out.label = "ensureGas:assign";
        return true;
      }
    }
    return false;
  }

  if (t == "expand")
  {
    const double target = n.has("targetCount") ? evalExpr(n.get("targetCount"), 2.0) : 2.0;
    const double minMinerals = n.has("minMinerals") ? evalExpr(n.get("minMinerals"), 400.0) : 400.0;
    const BWAPI::UnitType depot = self->getRace().getResourceDepot();
    if (!depot.isValid() || depot == BWAPI::UnitTypes::Unknown) return false;
    // countOwn(Zerg_Hatchery, true) automatically includes Lair & Hive so base count stays accurate.
    double dynTarget = target;
    const int curDepotsAll = countOwn(depot, true);
    const int curDepotsDone = countOwn(depot, false);
    if (static_cast<double>(curDepotsAll) >= dynTarget &&
        curDepotsAll < 8 && curDepotsAll == curDepotsDone &&
        !bb_.expansionSites.empty() &&
        bb_.minerals >= 750.0 && bb_.armySupply >= 24.0)
    {
      dynTarget = static_cast<double>(curDepotsAll + 1);
    }
    if (static_cast<double>(curDepotsAll) >= dynTarget) return false;
    if (bb_.expansionSites.empty()) return false;
    double need = minMinerals;
    if (static_cast<double>(depot.mineralPrice()) > need) need = static_cast<double>(depot.mineralPrice());
    if (!canBuildStructure(depot)) return false;
    out = Demand();
    out.kind = DemandKind::BuildStructure;
    out.unit = depot;
    out.placement = BuildPlacement::Expansion;
    out.minMinerals = need;
    out.label = "expand";
    return true;
  }

  if (t == "research")
  {
    const std::string& name = n.get("tech").asString();
    const BWAPI::TechType tech = BWAPI::TechType::getType(name);
    if (tech != BWAPI::TechTypes::Unknown && tech != BWAPI::TechTypes::None)
    {
      if (bb_.hasTech(tech) || bb_.isResearchingTech(tech)) return false;
      const BWAPI::UnitType producer = tech.whatResearches();
      const bool dedicatedAddonReady =
          (producer == BWAPI::UnitTypes::Terran_Physics_Lab ||
           producer == BWAPI::UnitTypes::Terran_Covert_Ops) &&
          countOwn(producer, false) > 0 && bb_.gas >= 250;
      const bool richLateUnlock = (bb_.supplyUsed >= 140.0 && bb_.gas >= 1200);

      // Do not spend resources researching a tech until at least one unit that uses it exists
      // (including in-training units), unless a dedicated addon or rich late-game bank is ready.
      const BWAPI::UnitType::set& users = tech.whatUses();
      if (!users.empty() && !dedicatedAddonReady && !richLateUnlock)
      {
        bool hasNonWorker = false;
        for (BWAPI::UnitType::set::const_iterator it = users.begin(); it != users.end(); ++it)
          if (it->isValid() && !it->isWorker()) { hasNonWorker = true; break; }
        bool hasUser = false;
        for (BWAPI::UnitType::set::const_iterator it = users.begin(); it != users.end(); ++it)
        {
          if (!it->isValid()) continue;
          if (hasNonWorker && it->isWorker()) continue;
          if (countOwn(*it, true) > 0) { hasUser = true; break; }
        }
        if (!hasUser) return false;
      }
      if (!producer.isValid() || !hasIdleResearchBuilding(producer))
      {
        if (bb_.countAll(producer) > 0 && bb_.countDone(producer) <= 0)
          logOnce("research:wait:" + name, "diag: research " + name + " waiting for " + producer.getName() +
                                           " (done=" + std::to_string(bb_.countDone(producer)) +
                                           " all=" + std::to_string(bb_.countAll(producer)) + ")");
        return false;
      }
      out = Demand();
      out.kind = DemandKind::Research;
      out.tech = tech;
      out.label = "research:" + name;
      return true;
    }
    const BWAPI::UpgradeType upg = BWAPI::UpgradeType::getType(name);
    if (upg != BWAPI::UpgradeTypes::Unknown && upg != BWAPI::UpgradeTypes::None)
    {
      BWAPI::Player self = BWAPI::Broodwar->self();
      const int curLvl = bb_.upgradeLevelOf(upg);
      const int maxLvl = self ? std::min(upg.maxRepeats(), self->getMaxUpgradeLevel(upg)) : upg.maxRepeats();
      if (maxLvl <= 0 || curLvl >= maxLvl || bb_.isUpgradingUpgrade(upg)) return false;
      const int nextLvl = curLvl + 1;
      const BWAPI::UnitType req = upg.whatsRequired(nextLvl);
      if (req.isValid() && req != BWAPI::UnitTypes::None && req != BWAPI::UnitTypes::Unknown &&
          countOwn(req, false) <= 0)
        return false;
      const BWAPI::UnitType producer = upg.whatUpgrades();
      const bool dedicatedAddonReady =
          (producer == BWAPI::UnitTypes::Terran_Physics_Lab ||
           producer == BWAPI::UnitTypes::Terran_Covert_Ops) &&
          countOwn(producer, false) > 0 && bb_.gas >= 250;
      const bool richLateUnlock = (bb_.supplyUsed >= 140.0 && bb_.gas >= 1200);

      // Do not spend resources upgrading until at least one unit that benefits from it exists
      // (including in-training units), unless a dedicated addon or rich late-game bank is ready.
      const BWAPI::UnitType::set& users = upg.whatUses();
      if (!users.empty() && !dedicatedAddonReady && !richLateUnlock)
      {
        bool hasNonWorker = false;
        for (BWAPI::UnitType::set::const_iterator it = users.begin(); it != users.end(); ++it)
          if (it->isValid() && !it->isWorker()) { hasNonWorker = true; break; }
        bool hasUser = false;
        for (BWAPI::UnitType::set::const_iterator it = users.begin(); it != users.end(); ++it)
        {
          if (!it->isValid()) continue;
          if (hasNonWorker && it->isWorker()) continue;
          if (countOwn(*it, true) > 0) { hasUser = true; break; }
        }
        if (!hasUser) return false;
      }
      if (!producer.isValid() || !hasIdleResearchBuilding(producer)) return false;
      out = Demand();
      out.kind = DemandKind::Research;
      out.upgrade = upg;
      out.label = "research:" + name + ((maxLvl > 1) ? (" Lv" + std::to_string(nextLvl)) : "");
      return true;
    }
    warnOnce("prod:tech:" + name, "unknown tech/upgrade in research: " + name);
    return false;
  }

  warnOnce("prod:" + t, "unknown production block: " + t);
  return false;
}

// ---------------------------------------------------------------- Tick

void Runtime::tickPlan()
{
  reloadPlanIfChanged();
  reloadRuntimeConfigIfChanged(true);
  sample();

  if (!firstTickLogged_)
  {
    firstTickLogged_ = true;
    logLine("first sample: workers=" + std::to_string(bb_.workers) +
            " minerals=" + std::to_string(bb_.minerals) +
            " gas=" + std::to_string(bb_.gas) +
            " supply=" + std::to_string(static_cast<int>(bb_.supplyUsed + 0.001)) + "/" +
            std::to_string(static_cast<int>(bb_.supplyTotal + 0.001)) +
            " localMin=" + std::to_string(bb_.localMineralPatches) +
            " localGas=" + std::to_string(bb_.localGeysers) +
            " optWorkers=" + std::to_string(bb_.optimalWorkers) +
            " mode=" + bb_.mode);
  }

  if (bb_.playerOrder != "none" && (bb_.seconds - bb_.playerOrderAt) > kPlayerOrderTtl)
    bb_.playerOrder = "none";

  DemandSet ds;
  if (!planValid_)
  {
    if (exec_) exec_->setDemands(ds);
    return;
  }

  const bool thuban = plan_.get("meta").get("name").asString() == "coop_protoss" &&
                      BWAPI::Broodwar->self() && BWAPI::Broodwar->self()->getRace() == BWAPI::Races::Protoss;
  thuban_.active = thuban;
  if (thuban) thuban_.support = profile_.get("support");
  const auto previous = bb_.order;
  runDecision(plan_.get("decision"), "d");
  // The launch threshold must not recall a wave after its first casualty.
  // Home emergencies and explicit player orders still take precedence.
  if (thuban && previous.kind == "attack" && bb_.mode == "develop" && bb_.playerOrder == "none" &&
      bb_.frame >= bb_.homeAlertUntil && !strikeSquadIds_.empty() && bb_.armySupply >= 20)
  {
    bb_.mode = "attack";
    bb_.order = previous;
    bb_.order.minArmySupply = 20;
  }
  evalProd(plan_.get("production"), "p", ds);
  priorityProduction_ = BWAPI::UnitTypes::None;
  arbiterGasReserve_ = 0;
  if (thuban)
  {
    protossProduction::schedule(*this, ds);
    if (priorityProduction_ == BWAPI::UnitTypes::None) protossArbiter::schedule(*this, ds);
    protossProduction::scale(*this, ds);
    protossDefense::schedule(*this, ds);
    protossProduction::balanceGround(*this, ds);
  }

  // Log the per-channel demand set when it changes: "demands -> train:... build:... ..."
  std::string sig = "demands ->";
  for (int ch = 0; ch < ChCount; ++ch)
  {
    if (ds.filled[ch]) sig += std::string(" ") + channelName(ch) + ":" + ds.slots[ch].label;
  }
  if (sig == "demands ->") sig += " none";
  if (sig != lastDemandLog_)
  {
    lastDemandLog_ = sig;
    logLine(sig);
  }
  if (exec_) exec_->setDemands(ds);
  updateBattleTelemetry();

  // Export atomic snapshots for the live HUD sidecar (~1s state, ~2s blackbox).
  ++snapshotCounter_;
  if (snapshotCounter_ == 1 || snapshotCounter_ % 2 == 0)
    exportStateSnapshot();
  if (snapshotCounter_ == 1 || snapshotCounter_ % 4 == 0)
    exportBlackBox();
}

// ---------------------------------------------------------------- Chat commands

void Runtime::parsePlayerOrder(const std::string& text, double now)
{
  const std::string low = toLowerAscii(text);
  std::string order;
  if (containsAny(low, kKwAttack) || containsAny(low, kKwAssist)) order = "attack";
  else if (containsAny(low, kKwDefend)) order = "defend";
  else if (containsAny(low, kKwFollow)) order = "follow";
  else if (containsAny(low, kKwHold)) order = "hold";
  if (!order.empty())
  {
    bb_.playerOrder = order;
    bb_.playerOrderAt = now;
    logLine("playerOrder -> " + order);
  }
}

void Runtime::handleChatCommand(const std::string& raw)
{
  const std::string text = trim(raw);
  const std::string low = toLowerAscii(text);
  if (low == "reload")
  {
    planMtime_ = 0ULL;
    nodeLastRun_.clear();
    logLine("chat command: reload");
    reloadPlanIfChanged();
    return;
  }
  if (low == "apm")
  {
    const int frame = BWAPI::Broodwar->getFrameCount();
    const std::string capStr = apm_.isUnlimited() ? "unlimited" : std::to_string(apm_.cap());
    const int cur = apm_.currentApm(frame);
    logLine("chat command: apm -> " + apm_.mode() + " (" + std::to_string(cur) + "/" + capStr + ")");
    if (!BWAPI::Broodwar->isReplay())
      BWAPI::Broodwar->sendTextEx(false, "[%s] APM: %d / %s (%s)", raceStrategy_->aiName(), cur, capStr.c_str(), apm_.mode().c_str());
    return;
  }
  if (low.size() > 4 && low.compare(0, 4, "apm ") == 0)
  {
    const std::string arg = toLowerAscii(trim(text.substr(4)));
    if (arg == "normal")
    {
      setApmMode("normal", 300, true);
      return;
    }
    if (arg == "pro")
    {
      setApmMode("pro", 550, true);
      return;
    }
    if (arg == "berserk" || arg == "unlimit" || arg == "unlimited" || arg == "0")
    {
      setApmMode("berserk", 0, true);
      return;
    }
    bool allDigits = !arg.empty();
    for (size_t i = 0; i < arg.size(); ++i)
    {
      if (arg[i] < '0' || arg[i] > '9') { allDigits = false; break; }
    }
    if (allDigits)
    {
      const int n = std::atoi(arg.c_str());
      if (n >= 60 && n <= 5000)
      {
        const std::string m = (n <= 350) ? "normal" : ((n <= 700) ? "pro" : "custom");
        setApmMode(m, n, true);
        return;
      }
    }
    logLine("chat command: invalid apm arg '" + arg + "' (use normal|pro|berserk|60..5000)");
    return;
  }
  if (low.size() > 5 && low.compare(0, 5, "plan ") == 0)
  {
    std::string name = trim(text.substr(5));
    std::string safe;
    for (size_t i = 0; i < name.size(); ++i)
    {
      const char c = name[i];
      const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
      if (ok) safe.push_back(c);
    }
    if (!safe.empty() && safe == name)
    {
      planPath_ = std::string(kPlanDir) + safe + ".json";
      planMtime_ = 0ULL;
      nodeLastRun_.clear();
      logLine("chat command: plan -> " + planPath_);
      reloadPlanIfChanged();
    }
    else
    {
      logLine("chat command: invalid plan name");
    }
    return;
  }
  parsePlayerOrder(text, bb_.seconds);
}

void Runtime::onSendText(const std::string& text)
{
  handleChatCommand(text);
}

void Runtime::onReceiveText(BWAPI::Player player, const std::string& text)
{
  if (!BWAPI::Broodwar->self() || !player) return;
  const int selfId = BWAPI::Broodwar->self()->getID();
  const int pid = player->getID();
  if (BWAPI::Broodwar->getFrameCount() <= bwai::Opening::lastFrame && identifyBwai(pid, text))
    return;
  if (pid == selfId || player->isAlly(BWAPI::Broodwar->self()))
  {
    parsePlayerOrder(text, bb_.seconds);
  }
}
}  // namespace scai
