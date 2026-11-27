/*
 * City Life
 * Copyright (C) 2026 iCore
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "CityLifeMgr.h"
#include "CityLifeCustomActivities.h"
#include "CityLifeCustomAppearance.h"
#include "CityLifeCustomBotPool.h"
#include "CityLifeCustomSocial.h"
#include "CityLifeHumanBehavior.h"
#include "LifeBotReservation.h"
#include "CoaWorldShield.h"
#include "CoaChatBridge.h"

#include "AreaDefines.h"
#include "BattlefieldMgr.h"
#include "Chat.h"
#include "Config.h"
#include "DatabaseEnv.h"
#include "DBCStores.h"
#include "GameTime.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "MapMgr.h"
#include "MotionMaster.h"
#include "MoveSplineInit.h"
#include "ObjectAccessor.h"
#include "ObjectGuid.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "Playerbots.h"
#include "PositionValue.h"
#include "Random.h"
#include "RandomPlayerbotMgr.h"
#include "SharedDefines.h"
#include "World.h"
#include "WorldSession.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <iterator>
#include <limits>
#include <map>
#include <shared_mutex>
#include <sstream>
#include <utility>

namespace
{
    constexpr float TwoPi = 6.28318530718f;
    constexpr uint32 ReservationSeconds = 20 * MINUTE;
    constexpr uint32 ReservationRefreshSeconds = 10 * MINUTE;
    constexpr uint32 DestinationAttempts = 6;
    constexpr uint32 MovementRetrySeconds = 15;
    constexpr uint32 MovementStallSeconds = 30;
    constexpr uint8 MovementRetryLimit = 3;
    constexpr float GroundLayerTolerance = 3.0f;
    constexpr float DestinationTolerance = 1.0f;

    /// Stable per bot, so the same residents walk and the same hurry every time.
    bool Walks(uint32 guidLow, uint32 percent)
    {
        if (percent >= 100)
            return true;
        if (percent == 0)
            return false;
        uint32 hash = guidLow * 2654435761u;
        hash ^= hash >> 16;
        return hash % 100 < percent;
    }
    constexpr float ArrivalTolerance = 1.5f;

    std::vector<std::pair<float, float>> FishingOffsets(CityLife::Spot const& spot, float spacing)
    {
        std::vector<std::pair<float, float>> offsets;
        if (!std::isfinite(spot.Radius) || spot.Radius < 0.0f)
            return offsets;
        // A bounded hexagonal grid provides real capacity; a full shoreline never falls back to stacking.
        int32 extent = static_cast<int32>(std::min(64.0f, std::ceil(spot.Radius / spacing)));
        for (int32 row = -extent; row <= extent; ++row)
            for (int32 column = -extent; column <= extent; ++column)
            {
                float x = (column + (row % 2 == 0 ? 0.0f : 0.5f)) * spacing;
                float y = row * spacing * 0.8660254f;
                if (std::hypot(x, y) <= spot.Radius && offsets.size() < 2000)
                    offsets.emplace_back(x, y);
            }
        std::stable_sort(offsets.begin(), offsets.end(), [](auto const& left, auto const& right)
        {
            return std::hypot(left.first, left.second) < std::hypot(right.first, right.second);
        });
        return offsets;
    }

    bool ResolveGround(Player* player, uint32 mapId, float x, float y, float& z)
    {
        MapEntry const* entry = sMapStore.LookupEntry(mapId);
        if (!player || !entry || entry->Instanceable() || !Acore::IsValidMapCoord(x, y, z))
            return false;

        Map* map = player->GetMapId() == mapId ? player->GetMap() : sMapMgr->CreateBaseMap(mapId);
        if (!map)
            return false;

        // Query the exact XY, but never snap an upstairs spot onto a distant floor below it.
        float ground = map->GetHeight(player->GetPhaseMask(), x, y, z + DestinationTolerance,
            true, GroundLayerTolerance * 2.0f);
        if (!std::isfinite(ground) || ground <= INVALID_HEIGHT ||
            std::abs(ground - z) > GroundLayerTolerance ||
            map->IsInWater(player->GetPhaseMask(), x, y, ground, player->GetCollisionHeight()))
            return false;

        // Missing MMAPs must not turn city movement into a straight-line shortcut.
        dtNavMeshQuery const* query = map->GetMapCollisionData().GetMMapData().GetNavMeshQuery();
        if (!query)
            return false;
        dtQueryFilter filter;
        filter.setIncludeFlags(NAV_GROUND);
        float const point[3] = {y, ground, x};
        float const extents[3] = {DestinationTolerance, DestinationTolerance, DestinationTolerance};
        float nearest[3] = {};
        dtPolyRef polygon = 0;
        if (dtStatusFailed(query->findNearestPoly(point, extents, &filter, &polygon, nearest)) || !polygon ||
            std::hypot(nearest[0] - y, nearest[2] - x) > DestinationTolerance ||
            std::abs(nearest[1] - ground) > DestinationTolerance)
            return false;
        z = ground;
        return true;
    }

    bool AtDestination(Player const* player, CityLife::Resident const& resident)
    {
        return player->GetMapId() == resident.TargetMap &&
            player->GetExactDist2d(resident.TargetX, resident.TargetY) <= ArrivalTolerance &&
            std::abs(player->GetPositionZ() - resident.TargetZ) <= DestinationTolerance;
    }


    std::string Lower(std::string value)
    {
        std::transform(value.begin(), value.end(), value.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return value;
    }

    std::vector<std::string> Tokenize(std::string const& text)
    {
        std::istringstream stream(text);
        std::vector<std::string> out;
        std::string token;
        while (stream >> token)
            out.push_back(token);
        return out;
    }

    uint32 GameTimeSeconds()
    {
        return static_cast<uint32>(GameTime::GetGameTime().count());
    }

    char const* TeamName(CityLife::TeamSide team)
    {
        switch (team)
        {
            case CityLife::TeamSide::Alliance:
                return "Alliance";
            case CityLife::TeamSide::Horde:
                return "Horde";
            default:
                return "Any";
        }
    }

    char const* RaceName(uint8 race)
    {
        switch (race)
        {
            case RACE_HUMAN:
                return "Human";
            case RACE_ORC:
                return "Orc";
            case RACE_DWARF:
                return "Dwarf";
            case RACE_NIGHTELF:
                return "Night Elf";
            case RACE_UNDEAD_PLAYER:
                return "Undead";
            case RACE_TAUREN:
                return "Tauren";
            case RACE_GNOME:
                return "Gnome";
            case RACE_TROLL:
                return "Troll";
            case RACE_BLOODELF:
                return "Blood Elf";
            case RACE_DRAENEI:
                return "Draenei";
            default:
                return "Other";
        }
    }

    bool ParseTeam(std::string token, CityLife::TeamSide& out)
    {
        token = Lower(token);
        if (token == "a" || token == "ally" || token == "alliance")
        {
            out = CityLife::TeamSide::Alliance;
            return true;
        }
        if (token == "h" || token == "horde")
        {
            out = CityLife::TeamSide::Horde;
            return true;
        }
        if (token == "any" || token == "both" || token == "neutral")
        {
            out = CityLife::TeamSide::Any;
            return true;
        }
        return false;
    }

    bool ParseUInt(std::string const& text, uint32& out)
    {
        try
        {
            size_t used = 0;
            unsigned long value = std::stoul(text, &used);
            if (used != text.size() || value > std::numeric_limits<uint32>::max())
                return false;
            out = static_cast<uint32>(value);
            return true;
        }
        catch (...)
        {
            return false;
        }
    }

    bool ParseFloat(std::string const& text, float& out)
    {
        try
        {
            size_t used = 0;
            out = std::stof(text, &used);
            return used == text.size();
        }
        catch (...)
        {
            return false;
        }
    }
}

namespace CityLife
{
    Manager& Manager::Instance()
    {
        static Manager instance;
        return instance;
    }

    void Manager::LoadConfig()
    {
        sCityLifeHumanBehavior.Reset();
        // Restore outfits with the old settings before reloading or disabling ambient roles.
        for (auto resident = _residents.begin(); resident != _residents.end();)
            if (resident->Custom != CustomRole::None && ReleaseResident(*resident, true))
                resident = _residents.erase(resident);
            else
                ++resident;

        bool wasEnabled = _enable;
        bool enabled = sConfigMgr->GetOption<bool>("CityLife.Enable", true);
        if (wasEnabled && !enabled && !_residents.empty())
            ReleaseAll(true);

        _enable = enabled;
        _debug = sConfigMgr->GetOption<bool>("CityLife.Debug", false);
        _startupDelaySeconds = sConfigMgr->GetOption<uint32>("CityLife.StartupDelaySeconds", 90);
        _tickSeconds = std::clamp<uint32>(sConfigMgr->GetOption<uint32>("CityLife.TickSeconds", 10), 5, 60);

        _usePlayerbotConfig = sConfigMgr->GetOption<bool>("CityLife.Bots.UsePlayerbotConfig", true);
        _botAccountPrefix = sConfigMgr->GetOption<std::string>("CityLife.Bots.AccountPrefix", "auto");
        _botAccountMin = sConfigMgr->GetOption<uint32>("CityLife.Bots.AccountMin", 0);
        _botAccountMax = sConfigMgr->GetOption<uint32>("CityLife.Bots.AccountMax", 0);
        _botQueryLimit = std::max<uint32>(50, sConfigMgr->GetOption<uint32>("CityLife.Bots.QueryLimit", 500));
        _skipGroupedBots = sConfigMgr->GetOption<bool>("CityLife.Bots.SkipGrouped", true);
        _respectPlayerbotActivity = sConfigMgr->GetOption<bool>("CityLife.Bots.RespectPlayerbotActivity", false);
        _returnBots = sConfigMgr->GetOption<bool>("CityLife.Bots.ReturnWhenReleased", true);
        _maxTotalPopulation = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("CityLife.Population.MaxTotal", 300), 1, 2000);
        _maxChangesPerTick = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("CityLife.Population.MaxChangesPerTick", 3), 1, 50);

        _timeScaling = sConfigMgr->GetOption<bool>("CityLife.Time.Enable", true);
        _morningMultiplier = std::min<uint32>(200,
            sConfigMgr->GetOption<uint32>("CityLife.Time.MorningMultiplierPct", 60));
        _dayMultiplier = std::min<uint32>(200,
            sConfigMgr->GetOption<uint32>("CityLife.Time.DayMultiplierPct", 80));
        _eveningMultiplier = std::min<uint32>(200,
            sConfigMgr->GetOption<uint32>("CityLife.Time.EveningMultiplierPct", 100));
        _nightMultiplier = std::min<uint32>(200,
            sConfigMgr->GetOption<uint32>("CityLife.Time.NightMultiplierPct", 25));

        _roaming = sConfigMgr->GetOption<bool>("CityLife.Behaviour.Relocate", true);
        _relocateMinSeconds = std::max<uint32>(30,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.RelocateMinSeconds", 180));
        _relocateMaxSeconds = std::max(_relocateMinSeconds,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.RelocateMaxSeconds", 600));
        _leashRadius = std::max<uint32>(10,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.LeashRadius", 35));
        _emotes = sConfigMgr->GetOption<bool>("CityLife.Behaviour.Emotes", true);
        _emoteChance = std::min<uint32>(100,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.EmoteChancePct", 35));
        _emoteMinSeconds = std::max<uint32>(30,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.EmoteMinSeconds", 120));
        _emoteMaxSeconds = std::max(_emoteMinSeconds,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.EmoteMaxSeconds", 360));
        _walkChance = std::min<uint32>(100,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.WalkChancePct", 85));
        _serviceSpotWeightMultiplier = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.ServiceSpotWeightMultiplierPct", 250), 100, 1000);
        _staticServiceChance = std::min<uint32>(100,
            sConfigMgr->GetOption<uint32>("CityLife.Behaviour.StaticServiceChancePct", 80));
        _shiftMinMinutes = sConfigMgr->GetOption<uint32>("CityLife.Behaviour.ServiceShiftMinMinutes", 20);
        _shiftMaxMinutes = std::max(_shiftMinMinutes, sConfigMgr->GetOption<uint32>("CityLife.Behaviour.ServiceShiftMaxMinutes", 60));
        _sitChance = std::min<uint32>(100, sConfigMgr->GetOption<uint32>("CityLife.Behaviour.SitChancePct", 60));
        _staticServiceHubs.clear();
        std::string staticHubs =
            sConfigMgr->GetOption<std::string>("CityLife.Behaviour.StaticServiceHubs", "Stormwind,Orgrimmar");
        std::replace(staticHubs.begin(), staticHubs.end(), ',', ' ');
        std::replace(staticHubs.begin(), staticHubs.end(), ';', ' ');
        for (std::string const& hub : Tokenize(staticHubs))
            _staticServiceHubs.insert(Lower(hub));
        _staticServiceCategories.clear();
        std::string staticCategories =
            sConfigMgr->GetOption<std::string>("CityLife.Behaviour.StaticServiceCategories", "auction,bank");
        std::replace(staticCategories.begin(), staticCategories.end(), ',', ' ');
        std::replace(staticCategories.begin(), staticCategories.end(), ';', ' ');
        for (std::string const& category : Tokenize(staticCategories))
            _staticServiceCategories.insert(Lower(category));
        _nonCombatStrategies = sConfigMgr->GetOption<std::string>("CityLife.Strategies.NonCombat",
            "+stay,-follow,-passive,-grind,-rpg,-travel,-duel,-pvp");
        _fixedLegendaryIdentity = sConfigMgr->GetOption<bool>("CityLife.Custom.Legendary.FixedIdentity", true);
        _fishingMinimumSpacing = std::clamp(
            sConfigMgr->GetOption<float>("FishingLife.MinimumSpacing", 2.0f), 0.5f, 20.0f);
        _fishingPauseDuringBattle = sConfigMgr->GetOption<bool>("FishingLife.Wintergrasp.PauseDuringBattle", true);
        _beggarWanderEnabled = sConfigMgr->GetOption<bool>("CityLife.Custom.Beggar.Wander.Enable", true);
        _beggarWanderRadius = sConfigMgr->GetOption<float>("CityLife.Custom.Beggar.Wander.Radius", 10.0f);
        _beggarWanderRadius = std::isfinite(_beggarWanderRadius) ?
            std::clamp(_beggarWanderRadius, 2.0f, 25.0f) : 10.0f;
        _beggarWanderMinSeconds = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("CityLife.Custom.Beggar.Wander.MinSeconds", 10), 5, 3600);
        _beggarWanderMaxSeconds = std::clamp<uint32>(
            sConfigMgr->GetOption<uint32>("CityLife.Custom.Beggar.Wander.MaxSeconds", 25),
            _beggarWanderMinSeconds, 3600);
        _beggarWanderWalk = sConfigMgr->GetOption<bool>("CityLife.Custom.Beggar.Wander.Walk", true);
        sCityLifeCustomBotPool.LoadConfig();
        sCityLifeCustomBotPool.LoadData();
        sCityLifeCustomActivities.LoadConfig();
        sCityLifeCustomSocial.LoadConfig();

        ImportPlayerbotDefaults();
        _botAccountCache.clear();
        _startupElapsedMs = 0;
        _timerMs = 0;
        _customTimerMs = 0;

        _databaseReady = VerifyDatabase();
        if (_enable && _databaseReady)
            _databaseReady = LoadData();
        if (_enable && !_databaseReady)
            _enable = false;
        sCityLifeCustomBotPool.SyncHubs(_enable ? EffectiveHubs() : std::vector<Hub>{});
        sCityLifeCustomActivities.LoadData();
        sCityLifeCustomSocial.LoadData();
        sCityLifeHumanBehavior.LoadConfig();

        LOG_INFO("module", "[CityLife] enable={} database={} hubs={} maxTotal={} timeScale={} prefix='{}'",
            _enable ? 1 : 0, _databaseReady ? 1 : 0, _hubs.size(), _maxTotalPopulation,
            _timeScaling ? 1 : 0, _botAccountPrefix);
    }

    void Manager::ImportPlayerbotDefaults()
    {
        if (!_usePlayerbotConfig)
            return;

        std::string configuredPrefix = sConfigMgr->GetOption<std::string>(
            "Playerbots.RandomBotAccountPrefix", "rndbot");
        uint32 loginDelay = sConfigMgr->GetOption<uint32>("Playerbots.DisabledWithoutRealPlayerLoginDelay", 30);
        std::string prefix = Lower(_botAccountPrefix);
        if (prefix.empty() || prefix == "auto" || prefix == "playerbot" || prefix == "playerbots")
            _botAccountPrefix = configuredPrefix;
        _startupDelaySeconds = std::max(_startupDelaySeconds, loginDelay);
    }

    bool Manager::VerifyDatabase()
    {
        if (!WorldDatabase.Query("SHOW TABLES LIKE 'city_life_hub'"))
        {
            LOG_ERROR("module", "[CityLife] Missing WORLD table city_life_hub. "
                "Apply data/sql/manual/world_city_life.sql");
            return false;
        }
        if (!WorldDatabase.Query("SHOW TABLES LIKE 'city_life_spot'"))
        {
            LOG_ERROR("module", "[CityLife] Missing WORLD table city_life_spot. "
                "Apply data/sql/manual/world_city_life.sql");
            return false;
        }
        return true;
    }

    /// World Journey (mod-world-journey) writes the bot level bracket of every zone into journey_zone at its
    /// start. A city hub takes the bracket of the zone its first spot stands in, so its residents follow the
    /// same journey as the world around them. Everything above the server's maximum level is clamped.
    void ApplyWorldJourneyLevels(std::vector<Hub>& hubs)
    {
        uint32 const serverMaxLevel = sWorld->getIntConfig(CONFIG_MAX_PLAYER_LEVEL);
        std::unordered_map<uint32, std::pair<uint8, uint8>> brackets;
        if (WorldDatabase.Query("SHOW TABLES LIKE 'journey_zone'"))
        {
            if (QueryResult result = WorldDatabase.Query(
                "SELECT zone, bot_min, bot_max FROM journey_zone WHERE bot_min > 0 AND bot_max >= bot_min"))
            {
                do
                {
                    Field* fields = result->Fetch();
                    brackets[fields[0].Get<uint32>()] = {
                        static_cast<uint8>(fields[1].Get<uint32>()),
                        static_cast<uint8>(fields[2].Get<uint32>()) };
                } while (result->NextRow());
            }
        }

        uint32 fromJourney = 0;
        for (Hub& hub : hubs)
        {
            uint32 minLevel = hub.MinLevel;
            uint32 maxLevel = hub.MaxLevel;

            // Custom roles and fishers keep their own levels; only the world brackets are for city hubs.
            if (hub.Custom == CustomRole::None && !hub.Spots.empty())
            {
                Spot const& spot = hub.Spots.front();
                Map* map = sMapMgr->FindMap(hub.MapId, 0);
                if (!map)
                    map = sMapMgr->CreateBaseMap(hub.MapId);
                if (map)
                {
                    uint32 const zoneId = map->GetZoneId(PHASEMASK_NORMAL, spot.X, spot.Y, spot.Z);
                    auto const found = brackets.find(zoneId);
                    if (found != brackets.end())
                    {
                        minLevel = found->second.first;
                        maxLevel = found->second.second;
                        ++fromJourney;
                    }
                }
            }

            minLevel = std::min<uint32>(minLevel, serverMaxLevel);
            maxLevel = std::min<uint32>(maxLevel, serverMaxLevel);
            if (maxLevel < minLevel)
                maxLevel = minLevel;

            if (minLevel != hub.MinLevel || maxLevel != hub.MaxLevel)
                LOG_INFO("module", "[CityLife] {}: level {}..{} -> {}..{} (World Journey / max level).",
                    hub.Name, hub.MinLevel, hub.MaxLevel, minLevel, maxLevel);
            hub.MinLevel = static_cast<uint8>(minLevel);
            hub.MaxLevel = static_cast<uint8>(maxLevel);
        }

        LOG_INFO("module", "[CityLife] World Journey levels: {} hubs use a journey zone bracket, max level {}.",
            fromJourney, serverMaxLevel);
    }

    bool Manager::LoadData()
    {
        std::vector<Hub> hubs;
        QueryResult hubResult = WorldDatabase.Query(
            "SELECT id,name,enabled,team,min_level,max_level,map_id,default_population,priority "
            "FROM city_life_hub ORDER BY priority DESC,id ASC");
        if (hubResult)
        {
            do
            {
                Field* fields = hubResult->Fetch();
                Hub hub;
                hub.Id = fields[0].Get<uint32>();
                hub.Name = fields[1].Get<std::string>();
                // The module's own quest system is gone; old quest hub rows are ignored even before the
                // cleanup SQL has run. The normal Playerbots do the questing.
                if (hub.Name.size() >= 8 && hub.Name.compare(hub.Name.size() - 8, 8, "Questing") == 0)
                    continue;
                hub.Enabled = fields[2].Get<uint8>() != 0;
                hub.Team = static_cast<TeamSide>(fields[3].Get<uint8>());
                hub.MinLevel = fields[4].Get<uint8>();
                hub.MaxLevel = fields[5].Get<uint8>();
                hub.MapId = fields[6].Get<uint32>();
                hub.DefaultPopulation = fields[7].Get<uint32>();
                hub.Priority = fields[8].Get<uint32>();
                std::string configPrefix = "CityLife.Hub." + hub.Name;
                hub.MinLevel = static_cast<uint8>(std::clamp<uint32>(
                    sConfigMgr->GetOption<uint32>(configPrefix + ".MinLevel", hub.MinLevel, false), 1, 80));
                hub.MaxLevel = static_cast<uint8>(std::clamp<uint32>(
                    sConfigMgr->GetOption<uint32>(configPrefix + ".MaxLevel", hub.MaxLevel, false), hub.MinLevel, 80));
                hub.ConfiguredPopulation = sConfigMgr->GetOption<uint32>(
                    configPrefix + ".Population", hub.DefaultPopulation, false);
                hub.Enabled = sConfigMgr->GetOption<bool>(
                    configPrefix + ".Enable", hub.Enabled, false);
                hub.UseTimeScaling = sConfigMgr->GetOption<bool>(configPrefix + ".TimeScaling", true, false);
                hub.ResidenceSeconds = sConfigMgr->GetOption<uint32>(
                    configPrefix + ".ResidenceSeconds", 0, false);
                sCityLifeCustomActivities.ConfigureHub(hub);
                hubs.push_back(hub);
            } while (hubResult->NextRow());
        }

        QueryResult spotResult = WorldDatabase.Query(
            "SELECT id,hub_id,name,category,x,y,z,o,radius,weight FROM city_life_spot "
            "WHERE enabled=1 ORDER BY hub_id,id");
        if (spotResult)
        {
            do
            {
                Field* fields = spotResult->Fetch();
                Spot spot;
                spot.Id = fields[0].Get<uint32>();
                spot.HubId = fields[1].Get<uint32>();
                spot.Name = fields[2].Get<std::string>();
                spot.Category = fields[3].Get<std::string>();
                spot.X = fields[4].Get<float>();
                spot.Y = fields[5].Get<float>();
                spot.Z = fields[6].Get<float>();
                spot.O = fields[7].Get<float>();
                spot.Radius = std::max(0.0f, fields[8].Get<float>());
                spot.Weight = std::max<uint32>(1, fields[9].Get<uint32>());

                auto hub = std::find_if(hubs.begin(), hubs.end(),
                    [&](Hub const& candidate) { return candidate.Id == spot.HubId; });
                if (hub != hubs.end())
                    hub->Spots.push_back(spot);
            } while (spotResult->NextRow());
        }

        ApplyWorldJourneyLevels(hubs);
        _hubs.swap(hubs);
        uint64 requestedPopulation = 0;
        for (Hub const& hub : _hubs)
            if (hub.Enabled)
                requestedPopulation += hub.ConfiguredPopulation;
        if (requestedPopulation > _maxTotalPopulation)
            LOG_WARN("module", "[CityLife] Configured population {} exceeds MaxTotal={}; "
                "lower-priority hubs may not reach their requested population.",
                requestedPopulation, _maxTotalPopulation);
        LOG_INFO("module", "[CityLife] Loaded {} hubs and {} residents remain reserved.",
            _hubs.size(), _residents.size());
        return !_hubs.empty();
    }

    TeamSide Manager::TeamForRace(uint8 race) const
    {
        switch (race)
        {
            case RACE_HUMAN:
            case RACE_DWARF:
            case RACE_NIGHTELF:
            case RACE_GNOME:
            case RACE_DRAENEI:
                return TeamSide::Alliance;
            case RACE_ORC:
            case RACE_UNDEAD_PLAYER:
            case RACE_TAUREN:
            case RACE_TROLL:
            case RACE_BLOODELF:
                return TeamSide::Horde;
            default:
                return TeamSide::Any;
        }
    }

    Player* Manager::FindPlayer(uint32 guidLow) const
    {
        ObjectGuid guid = ObjectGuid::Create<HighGuid::Player>(guidLow);
        if (Player* player = ObjectAccessor::FindConnectedPlayer(guid))
            return player;
        return ObjectAccessor::FindPlayer(guid);
    }

    bool Manager::IsConfiguredBotAccount(uint32 accountId)
    {
        if (!accountId)
            return false;
        auto cached = _botAccountCache.find(accountId);
        if (cached != _botAccountCache.end())
            return cached->second;

        bool rangeOk = _botAccountMax > 0 && _botAccountMax >= _botAccountMin &&
            accountId >= _botAccountMin && accountId <= _botAccountMax;
        bool prefixOk = false;
        if (!_botAccountPrefix.empty())
        {
            QueryResult result = LoginDatabase.Query("SELECT username FROM account WHERE id={} LIMIT 1", accountId);
            if (result)
            {
                std::string username = Lower(result->Fetch()[0].Get<std::string>());
                prefixOk = username.rfind(Lower(_botAccountPrefix), 0) == 0;
            }
        }

        bool accepted = rangeOk || prefixOk;
        _botAccountCache[accountId] = accepted;
        return accepted;
    }

    bool Manager::IsCandidate(Player* player)
    {
        if (!player || !player->GetSession() || !player->IsInWorld() || player->IsBeingTeleported())
            return false;
        if (!sRandomPlayerbotMgr.IsRandomBot(player) &&
            !sCityLifeCustomBotPool.IsManagedBot(player->GetGUID().GetCounter()) &&
            !IsConfiguredBotAccount(player->GetSession()->GetAccountId()))
            return false;
        if (PlayerbotsLife::IsReserved(player->GetGUID().GetCounter()))
            return false;
        if (sCityLifeCustomAppearance.HasPendingRecovery(player))
            return false;

        PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
        if (!ai || ::IsRealPlayer(player) || ai->HasGameClientMaster())
            return false;
        if (_respectPlayerbotActivity && !ai->AllowActivity(ALL_ACTIVITY))
            return false;
        if (!player->IsAlive() || player->IsInCombat() || player->IsInFlight() || player->duel ||
            player->IsFlying() || player->GetTransport() || player->GetVehicle() || player->GetTransGUID() ||
            player->HasUnitMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_DISABLE_GRAVITY |
                MOVEMENTFLAG_ONTRANSPORT | MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR))
            return false;
        if (player->InBattleground() || player->InBattlegroundQueue())
            return false;
        if (player->GetMap() && player->GetMap()->Instanceable())
            return false;
        if (_skipGroupedBots && player->GetGroup())
            return false;
        if (PlayerbotsLife::CoaShield::TakenByCoaWorld(player))
            return false;
        return !IsResident(player->GetGUID().GetCounter());
    }

    bool Manager::IsResidentUsable(Player* player) const
    {
        if (!player || !player->GetSession() || !player->IsInWorld())
            return false;
        if (!sRandomPlayerbotMgr.IsRandomBot(player) &&
            !sCityLifeCustomBotPool.IsManagedBot(player->GetGUID().GetCounter()) &&
            !const_cast<Manager*>(this)->IsConfiguredBotAccount(player->GetSession()->GetAccountId()))
            return false;
        PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
        if (!ai || ::IsRealPlayer(player) || ai->HasGameClientMaster())
            return false;
        if (!player->IsAlive() || player->IsInFlight() || player->duel)
            return false;
        if (player->InBattleground() || player->InBattlegroundQueue())
            return false;
        if (player->GetMap() && player->GetMap()->Instanceable())
            return false;
        if (_skipGroupedBots && player->GetGroup())
            return false;
        return true;
    }

    bool Manager::IsResident(uint32 guidLow) const
    {
        return std::any_of(_residents.begin(), _residents.end(),
            [&](Resident const& resident) { return resident.Bot.GuidLow == guidLow; });
    }

    std::vector<BotCandidate> Manager::LoadCandidates(Hub const& hub, bool applyLimit)
    {
        std::vector<BotCandidate> candidates;
        uint32 const now = GameTimeSeconds();
        std::vector<uint32> onlineGuids;
        {
            std::shared_lock<std::shared_mutex> playerLock(*HashMapHolder<Player>::GetLock());
            HashMapHolder<Player>::MapType const& players = ObjectAccessor::GetPlayers();
            onlineGuids.reserve(players.size());
            for (auto const& pair : players)
                if (pair.second)
                    onlineGuids.push_back(pair.second->GetGUID().GetCounter());
        }

        for (uint32 guidLow : onlineGuids)
        {
            Player* player = FindPlayer(guidLow);
            if (!player || player->GetLevel() < hub.MinLevel || player->GetLevel() > hub.MaxLevel)
                continue;
            if (!IsCandidate(player))
                continue;
            bool managed = sCityLifeCustomBotPool.IsManagedBot(guidLow);
            if ((managed && (hub.Custom == CustomRole::None ||
                !sCityLifeCustomBotPool.IsAssignedTo(guidLow, hub))) ||
                (hub.Custom == CustomRole::Legendary && _fixedLegendaryIdentity && !managed) ||
                !sCityLifeCustomActivities.CanUse(player, hub.Custom))
                continue;
            if (player->GetZoneId() == AREA_WINTERGRASP)
                continue;

            BotCandidate candidate;
            candidate.GuidLow = guidLow;
            candidate.AccountId = player->GetSession()->GetAccountId();
            candidate.Name = player->GetName();
            candidate.Level = player->GetLevel();
            candidate.Race = player->getRace();
            candidate.Team = TeamForRace(candidate.Race);
            if (hub.Team != TeamSide::Any && candidate.Team != hub.Team)
                continue;
            candidates.push_back(candidate);
        }

        if (applyLimit)
        {
            for (size_t i = candidates.size(); i > 1; --i)
                std::swap(candidates[i - 1], candidates[urand(0, static_cast<uint32>(i - 1))]);
            if (candidates.size() > _botQueryLimit)
                candidates.resize(_botQueryLimit);
        }
        return candidates;
    }

    Hub* Manager::FindHub(uint32 hubId)
    {
        auto found = std::find_if(_hubs.begin(), _hubs.end(),
            [&](Hub const& hub) { return hub.Id == hubId; });
        return found == _hubs.end() ? nullptr : &*found;
    }

    Hub* Manager::FindHub(std::string const& name)
    {
        std::string lowered = Lower(name);
        auto found = std::find_if(_hubs.begin(), _hubs.end(),
            [&](Hub const& hub) { return Lower(hub.Name) == lowered; });
        return found == _hubs.end() ? nullptr : &*found;
    }

    bool Manager::IsStaticServiceSpot(Hub const& hub, Spot const& spot) const
    {
        return _staticServiceHubs.find(Lower(hub.Name)) != _staticServiceHubs.end() &&
            _staticServiceCategories.find(Lower(spot.Category)) != _staticServiceCategories.end();
    }

    Spot const* Manager::SpotOf(Resident const& resident, Hub const& hub) const
    {
        for (Spot const& spot : hub.Spots)
            if (spot.Id == resident.SpotId)
                return &spot;
        return nullptr;
    }

    Spot const* Manager::ChooseSpot(Hub const& hub, uint32 ignoredSpotId, std::string const* avoidCategory) const
    {
        Spot const* best = nullptr;
        uint64 bestScore = std::numeric_limits<uint64>::max();
        bool hasAlternative = hub.Spots.size() > 1;
        // A round through the city: the next errand is somewhere else (bank, then mail, then the square ...).
        bool const otherKind = avoidCategory && std::any_of(hub.Spots.begin(), hub.Spots.end(),
            [&](Spot const& s) { return s.Category != *avoidCategory; });

        for (Spot const& spot : hub.Spots)
        {
            if (hasAlternative && spot.Id == ignoredSpotId)
                continue;
            if (otherKind && spot.Category == *avoidCategory)
                continue;
            uint32 occupants = static_cast<uint32>(std::count_if(_residents.begin(), _residents.end(),
                [&](Resident const& resident)
                {
                    return resident.HubId == hub.Id && resident.SpotId == spot.Id;
                }));
            if (hub.Custom == CustomRole::Fishing &&
                occupants >= FishingOffsets(spot, _fishingMinimumSpacing).size())
                continue;
            uint64 weight = spot.Weight;
            if (IsStaticServiceSpot(hub, spot))
                weight = weight * _serviceSpotWeightMultiplier / 100;
            uint64 score = (static_cast<uint64>(occupants) + 1) * 100000 /
                std::max<uint64>(1, weight) + urand(0, 100);
            if (score < bestScore)
            {
                bestScore = score;
                best = &spot;
            }
        }
        return best;
    }

    bool Manager::IsResident(Player* player) const
    {
        if (!player)
            return false;
        uint32 const guidLow = player->GetGUID().GetCounter();
        return std::any_of(_residents.begin(), _residents.end(),
            [&](Resident const& resident) { return resident.Bot.GuidLow == guidLow; });
    }

    std::string Manager::DescribeResident(Player* player) const
    {
        if (!player)
            return "";
        uint32 const guidLow = player->GetGUID().GetCounter();
        auto found = std::find_if(_residents.begin(), _residents.end(),
            [&](Resident const& resident) { return resident.Bot.GuidLow == guidLow; });
        if (found == _residents.end())
            return "";
        Resident const& resident = *found;
        auto hubIt = std::find_if(_hubs.begin(), _hubs.end(), [&](Hub const& hub) { return hub.Id == resident.HubId; });
        if (hubIt == _hubs.end())
            return "";
        Hub const& hub = *hubIt;
        std::string const city = !hub.CustomCity.empty() ? hub.CustomCity : hub.Name;

        switch (resident.Custom)
        {
            case CustomRole::Legendary:
            {
                std::string text = "You are one of the legendary veterans of " + city + ": you have fought in every "
                    "war, wear gear others only dream of and belong to a famous guild; between great deeds you idle in "
                    "the city, admired by passers-by. You speak like someone with nothing left to prove.";
                std::string const name = player->GetName();
                if (name == "Feles Noctis" || name == "Simple GeekAce")
                    text += " You are also one of the realm's first testers: you have seen every flaw of this world "
                            "and comment on it with weary sarcasm.";
                return text;
            }
            case CustomRole::Beggar:
                return "You are a penniless beggar in " + city + ", dressed in rags. You beg passers-by for a few coins, "
                       "dance for them now and then, and are touchingly grateful for any kindness - and a little bitter "
                       "towards those who walk past.";
            case CustomRole::Buyer:
                return "You are a buyer standing about in " + city + ", calling out for goods you want and paying fair "
                       "coin to anyone who brings them.";
            case CustomRole::TrainingDummy:
                return "You are practising your fighting skills on the training dummies of " + city + ", resting between "
                       "bouts.";
            case CustomRole::Fishing:
                return "You are fishing at the water in " + city + ". You love the quiet, the catch and a good fishing "
                       "story.";
            default:
                break;
        }

        // An ordinary resident: what the spot it stands at says about what it is doing.
        std::string doing = "spending some time in " + city;
        for (Spot const& spot : hub.Spots)
        {
            if (spot.Id != resident.SpotId)
                continue;
            if (spot.Category == "square")       doing = "hanging about the main square of " + city;
            else if (spot.Category == "mail")    doing = "at the mailbox in " + city + ", reading your letters";
            else if (spot.Category == "flight")  doing = "by the flight master in " + city + ", about to travel on";
            else if (spot.Category == "bank")    doing = "at the bank of " + city + ", sorting your belongings";
            else if (spot.Category == "quest")   doing = "near the quest givers of " + city + ", looking for work";
            else if (spot.Category == "auction") doing = "at the auction house of " + city + ", looking at the wares";
            else if (spot.Category == "inn")     doing = "resting at the inn of " + city;
            else if (spot.Category == "travel")  doing = "about to set off from " + city;
            break;
        }
        return "You are in the city between your travels: " + doing + ".";
    }

    uint32 Manager::CountResidents(uint32 hubId) const
    {
        return static_cast<uint32>(std::count_if(_residents.begin(), _residents.end(),
            [&](Resident const& resident) { return resident.HubId == hubId; }));
    }

    uint32 Manager::CurrentTimeMultiplier() const
    {
        if (!_timeScaling)
            return 100;

        std::time_t timestamp = std::time(nullptr);
        std::tm const* local = std::localtime(&timestamp);
        if (!local)
            return 100;
        std::tm localTime = *local;
        if (localTime.tm_hour >= 6 && localTime.tm_hour < 12)
            return _morningMultiplier;
        if (localTime.tm_hour >= 12 && localTime.tm_hour < 18)
            return _dayMultiplier;
        if (localTime.tm_hour >= 18)
            return _eveningMultiplier;
        return _nightMultiplier;
    }

    uint32 Manager::TargetPopulation(Hub const& hub) const
    {
        if (!hub.Enabled || hub.Spots.empty() || IsFishingPaused(hub))
            return 0;
        uint32 population = hub.UseTimeScaling ? static_cast<uint32>(std::lround(
            static_cast<double>(hub.ConfiguredPopulation) * CurrentTimeMultiplier() / 100.0)) :
            hub.ConfiguredPopulation;
        if (hub.Custom == CustomRole::Fishing)
        {
            uint32 capacity = 0;
            for (Spot const& spot : hub.Spots)
                capacity += static_cast<uint32>(FishingOffsets(spot, _fishingMinimumSpacing).size());
            population = std::min(population, capacity);
        }
        return population;
    }

    bool Manager::IsFishingPaused(Hub const& hub) const
    {
        if (!_fishingPauseDuringBattle || hub.Custom != CustomRole::Fishing ||
            hub.CustomCity.rfind("Wintergrasp", 0) != 0)
            return false;
        Battlefield* battlefield = sBattlefieldMgr->GetBattlefieldByBattleId(BATTLEFIELD_BATTLEID_WG);
        return battlefield && battlefield->IsWarTime();
    }

    std::vector<Hub> Manager::EffectiveHubs() const
    {
        std::vector<Hub> hubs = _hubs;
        uint32 remaining = _maxTotalPopulation;
        for (Hub& hub : hubs)
        {
            hub.ConfiguredPopulation = std::min(TargetPopulation(hub), remaining);
            remaining -= hub.ConfiguredPopulation;
            hub.Enabled = hub.Enabled && hub.ConfiguredPopulation != 0;
            hub.UseTimeScaling = false;
        }
        return hubs;
    }

    bool Manager::AssignSpot(Resident& resident, Hub const& hub, Spot const& spot, bool allowStationary)
    {
        Player* player = FindPlayer(resident.Bot.GuidLow);
        if (!player || !std::isfinite(spot.Radius) || !std::isfinite(spot.O))
            return false;

        bool fishing = hub.Custom == CustomRole::Fishing;
        std::vector<std::pair<float, float>> offsets = fishing ?
            FishingOffsets(spot, _fishingMinimumSpacing) : std::vector<std::pair<float, float>>{};
        uint32 attempts = fishing ? static_cast<uint32>(offsets.size()) : DestinationAttempts;
        for (uint32 attempt = 0; attempt < attempts; ++attempt)
        {
            bool fixed = hub.Custom == CustomRole::Legendary && _fixedLegendaryIdentity;
            uint32 slot = fixed ? sCityLifeCustomBotPool.GetSlot(resident.Bot.GuidLow) : 0;
            // A stable spiral keeps each named showoff at the same safe spot after restart.
            float const angle = fixed ? slot * 2.39996323f + attempt * 0.2f : frand(0.0f, TwoPi);
            float const distance = fixed ? std::min(spot.Radius, std::sqrt(static_cast<float>(slot)) * 2.5f) :
                (attempt + 1 < DestinationAttempts ? frand(0.0f, spot.Radius) : 0.0f);
            float const x = spot.X + (fishing ? offsets[attempt].first : std::cos(angle) * distance);
            float const y = spot.Y + (fishing ? offsets[attempt].second : std::sin(angle) * distance);
            float z = spot.Z;
            if (!ResolveGround(player, hub.MapId, x, y, z))
                continue;
            float facing = spot.O;
            if (fishing)
            {
                bool occupied = std::any_of(_residents.begin(), _residents.end(), [&](Resident const& other)
                {
                    return other.Bot.GuidLow != resident.Bot.GuidLow && other.Custom == CustomRole::Fishing &&
                        other.TargetMap == hub.MapId && std::abs(other.TargetZ - z) < GroundLayerTolerance &&
                        std::hypot(other.TargetX - x, other.TargetY - y) < _fishingMinimumSpacing - 0.01f;
                });
                if (occupied || !sCityLifeCustomActivities.FindFishingWater(player, hub.MapId, x, y, z, facing))
                    continue;
            }
            resident.HubId = hub.Id;
            resident.SpotId = spot.Id;
            resident.TargetMap = hub.MapId;
            resident.TargetX = x;
            resident.TargetY = y;
            resident.TargetZ = z;
            resident.TargetO = facing;
            resident.Stationary = allowStationary && IsStaticServiceSpot(hub, spot) &&
                urand(1, 100) <= _staticServiceChance;
            // A clerk-like resident works a shift at the bank or auction house, not the whole day.
            resident.StationaryUntil = resident.Stationary && _shiftMaxMinutes ?
                GameTimeSeconds() + urand(_shiftMinMinutes, _shiftMaxMinutes) * MINUTE : 0;
            if (hub.Custom != CustomRole::None)
            {
                resident.Stationary = true;
                resident.StationaryUntil = 0;
            }
            return true;
        }
        if (_debug)
            LOG_WARN("module", "[CityLife] No safe, unoccupied destination for {}/{}.", hub.Name, spot.Name);
        return false;
    }

    bool Manager::AddResident(Hub const& hub, uint32 targetPopulation)
    {
        Spot const* spot = ChooseSpot(hub);
        if (!spot)
            return false;
        std::vector<BotCandidate> candidates = LoadCandidates(hub);
        // A hand-authored special is not interchangeable with the generated roster: put it first so a
        // random already-resident legendary cannot make the hub look full and leave it on the street.
        if (hub.Custom == CustomRole::Legendary)
        {
            auto special = std::find_if(candidates.begin(), candidates.end(),
                [](BotCandidate const& bot) { return sCityLifeCustomBotPool.IsSpecialBot(bot.GuidLow); });
            if (special != candidates.end())
                std::rotate(candidates.begin(), special, special + 1);
        }
        if (candidates.empty())
        {
            if (hub.Custom != CustomRole::None)
            {
                Hub request = hub;
                request.ConfiguredPopulation = targetPopulation;
                sCityLifeCustomBotPool.RequestBot(request);
            }
            return false;
        }

        BotCandidate const& bot = candidates.front();
        Player* player = FindPlayer(bot.GuidLow);
        if (!IsCandidate(player))
            return false;
        PlayerbotsLife::ReservationOwner owner = hub.Custom == CustomRole::None ?
            PlayerbotsLife::ReservationOwner::CityLife : PlayerbotsLife::ReservationOwner::CustomLife;
        if (!PlayerbotsLife::TryReserve(bot.GuidLow, owner))
            return false;

        Resident resident;
        resident.Bot = bot;
        resident.Custom = hub.Custom;
        resident.OriginalMap = player->GetMapId();
        resident.OriginalX = player->GetPositionX();
        resident.OriginalY = player->GetPositionY();
        resident.OriginalZ = player->GetPositionZ();
        resident.OriginalO = player->GetOrientation();
        if (!AssignSpot(resident, hub, *spot, true))
        {
            PlayerbotsLife::Release(bot.GuidLow, owner);
            return false;
        }

        uint32 now = GameTimeSeconds();
        resident.NextMoveAt = now + urand(_relocateMinSeconds, _relocateMaxSeconds);
        if (hub.Custom == CustomRole::Beggar)
            resident.NextMoveAt = now + urand(_beggarWanderMinSeconds, _beggarWanderMaxSeconds);
        resident.NextEmoteAt = now + urand(_emoteMinSeconds, _emoteMaxSeconds);
        resident.NextReservationRefreshAt = now + ReservationRefreshSeconds;
        resident.ReleaseAt = hub.ResidenceSeconds == 0 ? 0 : now + hub.ResidenceSeconds;

        if (hub.Custom != CustomRole::None && !sCityLifeCustomActivities.Begin(player, hub.Custom))
        {
            PlayerbotsLife::Release(bot.GuidLow, owner);
            return false;
        }
        if (hub.Custom != CustomRole::None && sRandomPlayerbotMgr.IsRandomBot(player))
        {
            resident.OriginalRandomize = sRandomPlayerbotMgr.GetValue(bot.GuidLow, "randomize");
            resident.RandomizeHeld = true;
            sRandomPlayerbotMgr.SetValue(bot.GuidLow, "randomize", 1);
            sRandomPlayerbotMgr.ScheduleTeleport(bot.GuidLow,
                std::max(ReservationSeconds, hub.ResidenceSeconds + MINUTE));
        }

        if (!TeleportBot(player, hub.MapId, resident.TargetX, resident.TargetY, resident.TargetZ, resident.TargetO))
        {
            if (hub.Custom != CustomRole::None && !sCityLifeCustomActivities.End(player))
            {
                // Keep the bot reserved and paused until its durable equipment journal can be restored.
                _residents.push_back(resident);
                return true;
            }
            if (resident.RandomizeHeld)
            {
                sRandomPlayerbotMgr.SetValue(bot.GuidLow, "randomize", resident.OriginalRandomize);
                sRandomPlayerbotMgr.ScheduleTeleport(bot.GuidLow);
            }
            PlayerbotsLife::Release(bot.GuidLow, owner);
            return false;
        }
        ApplyCityStrategies(player);
        SetStayPosition(player, resident);
        if (sRandomPlayerbotMgr.IsRandomBot(player))
            sRandomPlayerbotMgr.ScheduleTeleport(bot.GuidLow,
                std::max(ReservationSeconds, hub.ResidenceSeconds + MINUTE));
        PlayerbotsLife::CoaShield::Claim(player);
        _residents.push_back(resident);

        if (_debug)
            LOG_INFO("module", "[CityLife] Added {} (level {}) to {}/{}.",
                bot.Name, bot.Level, hub.Name, spot->Name);
        return true;
    }

    bool Manager::ReleaseResident(Resident const& resident, bool returnHome)
    {
        sCityLifeHumanBehavior.Remove(resident.Bot.GuidLow);
        Player* player = FindPlayer(resident.Bot.GuidLow);
        if (resident.Custom == CustomRole::Beggar && player && !player->IsInCombat() &&
            resident.MovementSplineId && player->movespline->GetId() == resident.MovementSplineId)
            player->StopMoving();
        if (resident.Custom != CustomRole::None)
        {
            if (player && !sCityLifeCustomActivities.End(player))
                return false;
            sCityLifeCustomActivities.Forget(resident.Bot.GuidLow);
        }
        sCityLifeCustomSocial.Remove(resident.Bot.GuidLow);
        PlayerbotsLife::CoaShield::Unclaim(resident.Bot.GuidLow);
        if (resident.RandomizeHeld)
            sRandomPlayerbotMgr.SetValue(resident.Bot.GuidLow, "randomize", resident.OriginalRandomize);
        PlayerbotsLife::Release(resident.Bot.GuidLow, resident.Custom == CustomRole::None ?
            PlayerbotsLife::ReservationOwner::CityLife : PlayerbotsLife::ReservationOwner::CustomLife);
        if (!player || !player->GetSession())
            return true;

        if (resident.MovementSplineId != 0 && player->movespline->GetId() == resident.MovementSplineId &&
            !player->IsInCombat())
            player->StopMoving();
        ClearCityStrategies(player);
        if (sRandomPlayerbotMgr.IsRandomBot(player))
            sRandomPlayerbotMgr.ScheduleTeleport(resident.Bot.GuidLow);
        if (returnHome && !player->IsBeingTeleported() && !player->IsInCombat())
        {
            if (!TeleportBot(player, resident.OriginalMap, resident.OriginalX, resident.OriginalY,
                resident.OriginalZ, resident.OriginalO) && _debug)
                LOG_WARN("module", "[CityLife] {} could not return safely; released at current position.",
                    resident.Bot.Name);
        }
        return true;
    }

    void Manager::ReleaseAll(bool returnHome)
    {
        std::erase_if(_residents, [&](Resident const& resident)
        {
            return ReleaseResident(resident, returnHome && _returnBots);
        });
    }

    void Manager::RemoveUnavailableResidents()
    {
        uint32 now = GameTimeSeconds();
        auto resident = _residents.begin();
        while (resident != _residents.end())
        {
            Player* player = FindPlayer(resident->Bot.GuidLow);
            Hub* hub = FindHub(resident->HubId);
            bool residenceExpired = resident->ReleaseAt != 0 && resident->ReleaseAt <= now && player &&
                !player->IsInCombat() && !player->IsBeingTeleported();
            bool const movementUnavailable = player && !player->IsBeingTeleported() &&
                (player->IsFlying() || player->GetTransport() || player->GetVehicle() || player->GetTransGUID() ||
                    player->HasUnitMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_DISABLE_GRAVITY |
                        MOVEMENTFLAG_ONTRANSPORT) || (hub && player->GetMapId() != hub->MapId));
            if (!hub || !IsResidentUsable(player) || residenceExpired || movementUnavailable)
            {
                if (ReleaseResident(*resident, residenceExpired && _returnBots))
                    resident = _residents.erase(resident);
                else
                    ++resident;
            }
            else
                ++resident;
        }
    }

    void Manager::MaintainPopulation()
    {
        RemoveUnavailableResidents();
        sCityLifeCustomBotPool.SyncHubs(EffectiveHubs());

        std::unordered_map<uint32, uint32> targets;
        uint32 remaining = _maxTotalPopulation;
        for (Hub const& hub : _hubs)
        {
            uint32 target = std::min(TargetPopulation(hub), remaining);
            targets[hub.Id] = target;
            remaining -= target;
        }

        uint32 changes = 0;
        for (Hub const& hub : _hubs)
        {
            uint32 target = targets[hub.Id];
            while (CountResidents(hub.Id) > target && changes < _maxChangesPerTick)
            {
                auto found = std::find_if(_residents.rbegin(), _residents.rend(),
                    [&](Resident const& resident)
                    {
                        Player* player = FindPlayer(resident.Bot.GuidLow);
                        return resident.HubId == hub.Id && player && !player->IsInCombat() &&
                            !player->IsBeingTeleported();
                    });
                if (found == _residents.rend())
                    break;
                auto eraseAt = std::next(found).base();
                if (!ReleaseResident(*eraseAt, _returnBots))
                    break;
                _residents.erase(eraseAt);
                ++changes;
            }
        }

        std::unordered_set<uint32> blockedHubs;
        while (changes < _maxChangesPerTick)
        {
            Hub const* selectedHub = nullptr;
            uint32 selectedCurrent = 0;
            uint32 selectedTarget = 0;
            for (Hub const& hub : _hubs)
            {
                uint32 target = targets[hub.Id];
                uint32 current = CountResidents(hub.Id);
                if (current >= target || blockedHubs.find(hub.Id) != blockedHubs.end())
                    continue;

                bool lowerFillRatio = selectedHub &&
                    static_cast<uint64>(current) * selectedTarget <
                    static_cast<uint64>(selectedCurrent) * target;
                if (!selectedHub || lowerFillRatio)
                {
                    selectedHub = &hub;
                    selectedCurrent = current;
                    selectedTarget = target;
                }
            }

            if (!selectedHub)
                break;
            if (AddResident(*selectedHub, selectedTarget))
            {
                ++changes;
                continue;
            }

            blockedHubs.insert(selectedHub->Id);
            if (_debug)
                LOG_INFO("module", "[CityLife] {} needs {} bots but only {} are available.",
                    selectedHub->Name, selectedTarget, selectedCurrent);
        }
    }

    void Manager::RelocateResident(Resident& resident, Hub const& hub)
    {
        Spot const* current = SpotOf(resident, hub);
        Spot const* spot = ChooseSpot(hub, resident.SpotId, current ? &current->Category : nullptr);
        if (!spot)
            return;

        resident.NextMoveAt = GameTimeSeconds() + urand(_relocateMinSeconds, _relocateMaxSeconds);
        if (!AssignSpot(resident, hub, *spot, false))
            return;
        Player* player = FindPlayer(resident.Bot.GuidLow);
        if (!player)
            return;
        resident.MovementRetries = 0;
        resident.RetryMoveAt = GameTimeSeconds();
        if (player->getStandState() != UNIT_STAND_STATE_STAND)
            player->SetStandState(UNIT_STAND_STATE_STAND);
        if (!StartMovement(player, resident))
        {
            resident.MovementRetries = 1;
            resident.RetryMoveAt += MovementRetrySeconds;
            return;
        }

        if (_debug)
            LOG_INFO("module", "[CityLife] {} walks to {}/{}.", resident.Bot.Name, hub.Name, spot->Name);
    }

    Spot const* Manager::BeggarAnchor(Resident const& resident) const
    {
        auto hub = std::find_if(_hubs.begin(), _hubs.end(), [&](Hub const& candidate)
        {
            return candidate.Id == resident.HubId;
        });
        if (hub == _hubs.end())
            return nullptr;
        auto spot = std::find_if(hub->Spots.begin(), hub->Spots.end(), [&](Spot const& candidate)
        {
            return candidate.Id == resident.SpotId;
        });
        return spot == hub->Spots.end() ? nullptr : &*spot;
    }

    void Manager::WanderBeggar(Player* player, Resident& resident, Hub const& hub)
    {
        resident.NextMoveAt = GameTimeSeconds() + urand(_beggarWanderMinSeconds, _beggarWanderMaxSeconds);
        Spot const* anchor = BeggarAnchor(resident);
        if (!anchor)
            return;
        Spot area = *anchor;
        area.Radius = _beggarWanderRadius;
        for (uint32 attempt = 0; attempt < DestinationAttempts; ++attempt)
        {
            Resident destination = resident;
            if (!AssignSpot(destination, hub, area, false) ||
                player->GetExactDist2d(destination.TargetX, destination.TargetY) < 2.0f)
                continue;
            destination.MovementRetries = 0;
            destination.RetryMoveAt = 0;
            if (!StartMovement(player, destination))
                continue;
            resident = std::move(destination);
            return;
        }
    }

    void Manager::MaintainResidents()
    {
        uint32 now = GameTimeSeconds();
        for (Resident& resident : _residents)
        {
            Hub* hub = FindHub(resident.HubId);
            Player* player = FindPlayer(resident.Bot.GuidLow);
            if (!hub || !player || player->IsBeingTeleported())
                continue;

            if (resident.NextReservationRefreshAt <= now && sRandomPlayerbotMgr.IsRandomBot(player))
            {
                sRandomPlayerbotMgr.ScheduleTeleport(resident.Bot.GuidLow,
                    std::max(ReservationSeconds, hub->ResidenceSeconds + MINUTE));
                resident.NextReservationRefreshAt = now + ReservationRefreshSeconds;
                if (resident.Custom != CustomRole::None)
                    sRandomPlayerbotMgr.SetValue(resident.Bot.GuidLow, "randomize", 1);
            }

            // Talking with someone (mod-ollama-chat-coa): the walk to the next spot waits until they are done.
            if (CoaChatBridge::IsTalking(player))
            {
                resident.NextMoveAt = std::max(resident.NextMoveAt, GameTimeSeconds() + 10);
                continue;
            }

            if (player->IsInCombat() || player->duel || player->IsInFlight() ||
                player->IsNonMeleeSpellCast(false))
            {
                // Combat owns movement now. Resume with a fresh path, not an expired transit timeout.
                if (resident.Travelling)
                {
                    resident.Travelling = false;
                    resident.MovementRetries = 0;
                }
                resident.RetryMoveAt = now + MovementRetrySeconds;
                continue;
            }

            if (resident.Custom == CustomRole::Beggar)
            {
                if (player->GetTradeData())
                {
                    if (resident.MovementSplineId && player->movespline->GetId() == resident.MovementSplineId)
                        player->StopMoving();
                    resident.Travelling = false;
                    resident.MovementSplineId = 0;
                    resident.MovementRetries = 0;
                    resident.RetryMoveAt = 0;
                    resident.NextMoveAt = now + urand(_beggarWanderMinSeconds, _beggarWanderMaxSeconds);
                    continue;
                }
                if (!resident.Travelling && !sCityLifeCustomActivities.CanBeggarWander(player))
                    continue;
            }

            ApplyCityStrategies(player);
            if (resident.Travelling)
            {
                if (AtDestination(player, resident))
                    FinishMovement(player, resident, true);
                else
                {
                    if (player->GetExactDist(resident.ProgressX, resident.ProgressY, resident.ProgressZ) >= 1.0f)
                    {
                        resident.ProgressX = player->GetPositionX();
                        resident.ProgressY = player->GetPositionY();
                        resident.ProgressZ = player->GetPositionZ();
                        resident.LastProgressAt = now;
                    }
                    bool const ownsSpline = player->movespline->GetId() == resident.MovementSplineId;
                    if (ownsSpline && !player->movespline->Finalized() &&
                        now < resident.MovementDeadlineAt && now < resident.LastProgressAt + MovementStallSeconds)
                        continue;
                    if (ownsSpline)
                        player->StopMoving();
                    resident.Travelling = false;
                    resident.MovementSplineId = 0;
                    resident.RetryMoveAt = now + MovementRetrySeconds;
                    if (++resident.MovementRetries >= MovementRetryLimit)
                        FinishMovement(player, resident, false);
                }
                continue;
            }

            bool const drifted = player->GetMapId() != hub->MapId ||
                player->GetExactDist2d(resident.TargetX, resident.TargetY) > _leashRadius;
            bool const idleDisplaced = !player->isMoving() &&
                (player->GetExactDist2d(resident.TargetX, resident.TargetY) > 3.0f ||
                    std::abs(player->GetPositionZ() - resident.TargetZ) > DestinationTolerance);
            if ((resident.RetryMoveAt != 0 || drifted || idleDisplaced) && !AtDestination(player, resident))
            {
                if (resident.RetryMoveAt <= now && !StartMovement(player, resident))
                {
                    resident.RetryMoveAt = now + MovementRetrySeconds;
                    if (++resident.MovementRetries >= MovementRetryLimit)
                        FinishMovement(player, resident, false);
                }
                continue;
            }
            resident.RetryMoveAt = 0;

            if (resident.Custom == CustomRole::Beggar && _beggarWanderEnabled && resident.NextMoveAt <= now)
            {
                WanderBeggar(player, resident, *hub);
                continue;
            }

            if (resident.Stationary && resident.StationaryUntil && now >= resident.StationaryUntil)
            {
                resident.Stationary = false;     // the shift is over: off on its round through the city
                resident.StationaryUntil = 0;
                resident.NextMoveAt = now;
            }

            if (_roaming && !resident.Stationary && resident.NextMoveAt <= now &&
                !sCityLifeCustomSocial.IsConversing(resident.Bot.GuidLow))
            {
                RelocateResident(resident, *hub);
                continue;
            }

            SetStayPosition(player, resident);

            if (resident.Custom != CustomRole::None)
                continue;

            if (_emotes && resident.NextEmoteAt <= now &&
                !sCityLifeCustomSocial.IsConversing(resident.Bot.GuidLow))
            {
                Spot const* here = SpotOf(resident, *hub);
                bool const restful = here && (here->Category == "inn" || here->Category == "square");
                // At the inn, and now and then on the square, a resident sits down for its stay.
                if (restful && !player->isMoving() && player->getStandState() == UNIT_STAND_STATE_STAND &&
                    urand(1, 100) <= (here->Category == "inn" ? 100 : _sitChance / 2))
                    player->SetStandState(UNIT_STAND_STATE_SIT);
                else if (!player->isMoving() && urand(1, 100) <= _emoteChance)
                    TryEmote(player);
                resident.NextEmoteAt = now + urand(_emoteMinSeconds, _emoteMaxSeconds);
            }
        }
    }

    void Manager::ApplyCityStrategies(Player* player) const
    {
        if (PlayerbotAI* ai = GET_PLAYERBOT_AI(player))
        {
            bool needsUpdate = false;
            for (char const* strategy : {"stay", "follow", "passive", "grind", "rpg", "new rpg", "travel",
                "move random", "collision", "move from group", "quest", "loot", "gather", "duel", "pvp",
                "bg", "lfg", "start duel"})
                needsUpdate = needsUpdate || ai->HasStrategy(strategy, BOT_STATE_NON_COMBAT);
            if (needsUpdate)
            {
                ai->ChangeStrategy(_nonCombatStrategies, BOT_STATE_NON_COMBAT);
                // City Life owns non-combat transit; stay's return action otherwise launches its own path.
                // Combat strategies are untouched so residents can still defend themselves.
                ai->ChangeStrategy("-stay,-follow,-passive,-grind,-rpg,-new rpg,-travel,-move random,"
                    "-collision,-move from group,-quest,-loot,-gather,-duel,-pvp,-bg,-lfg,-start duel",
                    BOT_STATE_NON_COMBAT);
            }
        }
    }

    void Manager::SetStayPosition(Player* player, Resident const& /*resident*/) const
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
        if (!ai)
            return;
        PositionMap& positions = ai->GetAiObjectContext()->GetValue<PositionMap&>("position")->Get();
        PositionInfo stay = positions["stay"];
        stay.Set(player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetMapId());
        positions["stay"] = stay;
    }

    void Manager::ClearCityStrategies(Player* player) const
    {
        PlayerbotAI* ai = GET_PLAYERBOT_AI(player);
        if (!ai)
            return;
        PositionMap& positions = ai->GetAiObjectContext()->GetValue<PositionMap&>("position")->Get();
        PositionInfo stay = positions["stay"];
        stay.Reset();
        positions["stay"] = stay;
        ai->rpgInfo.Reset();
        ai->ResetStrategies();
    }

    bool Manager::TeleportBot(Player* player, uint32 mapId, float x, float y, float z, float o) const
    {
        if (!std::isfinite(o) || !ResolveGround(player, mapId, x, y, z) ||
            !player->TeleportTo(mapId, x, y, z, o))
            return false;
        player->GetMotionMaster()->Clear(false);
        player->GetMotionMaster()->MoveIdle();
        return true;
    }

    bool Manager::StartMovement(Player* player, Resident& resident) const
    {
        if (!player || player->GetMapId() != resident.TargetMap || player->IsBeingTeleported() ||
            player->IsInCombat() || player->IsNonMeleeSpellCast(false) ||
            (resident.Custom == CustomRole::Beggar && player->GetTradeData()) ||
            player->HasUnitState(UNIT_STATE_NOT_MOVE) || player->GetTransport() || player->GetVehicle() ||
            player->GetTransGUID() || player->IsFlying() ||
            player->HasUnitMovementFlag(MOVEMENTFLAG_CAN_FLY | MOVEMENTFLAG_DISABLE_GRAVITY |
                MOVEMENTFLAG_ONTRANSPORT | MOVEMENTFLAG_FALLING | MOVEMENTFLAG_FALLING_FAR))
            return false;

        sCityLifeHumanBehavior.Wake(player);
        // Synchronize the spline position before validation, and remove any old movement generator.
        player->StopMoving();
        player->GetMotionMaster()->Clear(false);
        player->GetMotionMaster()->MoveIdle();
        float sourceZ = player->GetPositionZ();
        float targetZ = resident.TargetZ;
        if (!ResolveGround(player, resident.TargetMap, player->GetPositionX(), player->GetPositionY(), sourceZ) ||
            std::abs(sourceZ - player->GetPositionZ()) > DestinationTolerance ||
            !ResolveGround(player, resident.TargetMap, resident.TargetX, resident.TargetY, targetZ) ||
            std::abs(targetZ - resident.TargetZ) > DestinationTolerance)
            return false;

        PathGenerator path(player);
        path.SetSlopeCheck(true);
        if (!path.CalculatePath(resident.TargetX, resident.TargetY, targetZ, false) ||
            path.GetPathType() != PATHFIND_NORMAL || path.GetPath().size() < 2)
            return false;

        auto matchesTarget = [&](G3D::Vector3 const& point)
        {
            return std::hypot(point.x - resident.TargetX, point.y - resident.TargetY) <= DestinationTolerance &&
                std::abs(point.z - targetZ) <= DestinationTolerance;
        };
        if (!matchesTarget(path.GetActualEndPosition()) || !matchesTarget(path.GetPath().back()))
            return false;
        Spot const* anchor = resident.Custom == CustomRole::Beggar ? BeggarAnchor(resident) : nullptr;
        float wanderRadius = anchor ? std::max(_beggarWanderRadius,
            player->GetExactDist2d(anchor->X, anchor->Y)) + DestinationTolerance : 0.0f;
        for (G3D::Vector3 const& point : path.GetPath())
        {
            float ground = point.z;
            if (!ResolveGround(player, resident.TargetMap, point.x, point.y, ground) ||
                std::abs(ground - point.z) > DestinationTolerance ||
                (anchor && (std::hypot(point.x - anchor->X, point.y - anchor->Y) > wanderRadius ||
                    std::abs(point.z - anchor->Z) > GroundLayerTolerance)))
                return false;
        }

        ApplyCityStrategies(player);
        SetStayPosition(player, resident);
        player->SetStandState(UNIT_STAND_STATE_STAND);
        Movement::MoveSplineInit movement(player);
        movement.MovebyPath(path.GetPath());
        movement.SetWalk(resident.Custom == CustomRole::Beggar ? _beggarWanderWalk : Walks(resident.Bot.GuidLow, _walkChance));
        movement.SetFacing(resident.TargetO);
        int32 const duration = movement.Launch();
        if (duration <= 0)
            return false;

        uint32 const now = GameTimeSeconds();
        resident.TargetZ = targetZ;
        resident.Travelling = true;
        resident.MovementSplineId = player->movespline->GetId();
        resident.MovementDeadlineAt = now + static_cast<uint32>(duration) / IN_MILLISECONDS +
            std::max(MovementStallSeconds, _tickSeconds * 2);
        resident.LastProgressAt = now;
        resident.ProgressX = player->GetPositionX();
        resident.ProgressY = player->GetPositionY();
        resident.ProgressZ = player->GetPositionZ();
        resident.RetryMoveAt = 0;
        return true;
    }

    void Manager::FinishMovement(Player* player, Resident& resident, bool arrived) const
    {
        if (resident.MovementSplineId != 0 && player->movespline->GetId() == resident.MovementSplineId)
            player->StopMoving();
        resident.Travelling = false;
        resident.MovementSplineId = 0;
        resident.MovementRetries = 0;
        resident.RetryMoveAt = 0;
        // Give up at the actual position, never teleport to an unreachable or unvalidated endpoint.
        if (!arrived)
        {
            // A beggar keeps its original square anchor even if an interrupted walk ends elsewhere.
            if (resident.Custom != CustomRole::Beggar)
                resident.SpotId = 0;
            resident.TargetMap = player->GetMapId();
            resident.TargetX = player->GetPositionX();
            resident.TargetY = player->GetPositionY();
            resident.TargetZ = player->GetPositionZ();
            resident.TargetO = player->GetOrientation();
            if (_debug)
                LOG_WARN("module", "[CityLife] {} stopped after {} movement retries; no teleport used.",
                    resident.Bot.Name, MovementRetryLimit);
        }
        resident.NextMoveAt = GameTimeSeconds() + urand(_relocateMinSeconds, _relocateMaxSeconds);
        if (resident.Custom == CustomRole::Beggar)
            resident.NextMoveAt = GameTimeSeconds() + urand(_beggarWanderMinSeconds, _beggarWanderMaxSeconds);
        SetStayPosition(player, resident);
    }

    void Manager::TryEmote(Player* player) const
    {
        switch (urand(0, 5))
        {
            case 0:
                player->HandleEmoteCommand(EMOTE_ONESHOT_TALK);
                break;
            case 1:
                player->HandleEmoteCommand(EMOTE_ONESHOT_WAVE);
                break;
            case 2:
                player->HandleEmoteCommand(EMOTE_ONESHOT_BOW);
                break;
            case 3:
                player->HandleEmoteCommand(EMOTE_ONESHOT_LAUGH);
                break;
            case 4:
                player->HandleEmoteCommand(EMOTE_ONESHOT_POINT);
                break;
            default:
                player->HandleEmoteCommand(EMOTE_ONESHOT_CHEER);
                break;
        }
    }

    void Manager::MaintainCustomResidents()
    {
        for (auto resident = _residents.begin(); resident != _residents.end();)
        {
            if (resident->Custom == CustomRole::None)
            {
                ++resident;
                continue;
            }
            Player* player = FindPlayer(resident->Bot.GuidLow);
            Hub* hub = FindHub(resident->HubId);
            bool usable = _enable && hub && hub->Enabled && !IsFishingPaused(*hub) && IsResidentUsable(player) &&
                sCityLifeCustomActivities.IsActive(resident->Bot.GuidLow) &&
                !player->GetGroup() &&
                player->GetLevel() >= hub->MinLevel && player->GetLevel() <= hub->MaxLevel &&
                sCityLifeCustomActivities.IsSafeCombat(player);
            if (!usable)
            {
                if (ReleaseResident(*resident, _returnBots))
                    resident = _residents.erase(resident);
                else
                    ++resident;
                continue;
            }
            if (!player->IsBeingTeleported() && !CoaChatBridge::IsTalking(player))
                sCityLifeCustomActivities.Update(player, *resident);
            ++resident;
        }
    }

    void Manager::UpdateSocialResidents()
    {
        std::vector<uint32> eligible;
        eligible.reserve(_residents.size());
        for (Resident const& resident : _residents)
        {
            if (resident.Custom != CustomRole::None || resident.Travelling ||
                resident.RetryMoveAt != 0)
                continue;
            Player* player = FindPlayer(resident.Bot.GuidLow);
            if (IsResidentUsable(player) && !player->IsInCombat() && !player->isMoving() &&
                !player->IsBeingTeleported() && !player->IsNonMeleeSpellCast(false))
                eligible.push_back(resident.Bot.GuidLow);
        }
        sCityLifeCustomSocial.Update(eligible);
    }

    void Manager::UpdateHumanBehaviorResidents()
    {
        std::vector<HumanBehaviorBot> candidates;
        candidates.reserve(_residents.size());
        uint32 const now = GameTimeSeconds();
        for (Resident const& resident : _residents)
        {
            if (resident.Custom != CustomRole::None)
                continue;
            // Only established idle city residents can sit or summon. Questers keep all their tasks.
            // The longest configurable sit is 60 seconds; do not start one near a scheduled move.
            bool const idle = !resident.Travelling && !resident.RetryMoveAt &&
                (resident.Stationary || !_roaming || resident.NextMoveAt > now + 60) &&
                !sCityLifeCustomSocial.IsConversing(resident.Bot.GuidLow);
            candidates.push_back({resident.Bot.GuidLow, idle});
        }
        sCityLifeHumanBehavior.Update(candidates);
    }

    void Manager::OnPlayerBeforeLogout(Player* player)
    {
        if (!player)
            return;
        uint32 guid = player->GetGUID().GetCounter();
        sCityLifeHumanBehavior.Remove(guid);
        auto resident = std::find_if(_residents.begin(), _residents.end(),
            [guid](Resident const& candidate) { return candidate.Bot.GuidLow == guid; });
        if (resident != _residents.end() && ReleaseResident(*resident, false))
            _residents.erase(resident);
        sCityLifeCustomSocial.Remove(guid);
        // This also retries an interrupted outfit that never reached an active resident assignment.
        sCityLifeCustomAppearance.RecoverOnLogin(player);
    }

    void Manager::Shutdown()
    {
        sCityLifeHumanBehavior.Reset();
        ReleaseAll(false);
        sCityLifeCustomBotPool.Shutdown();
    }

    void Manager::Update(uint32 diff)
    {
        // Owned headless sessions need login callbacks/packet/teleport processing every world tick,
        // including while City Life is disabled and existing sessions are being drained.
        sCityLifeCustomBotPool.Update();
        if (_customTimerMs <= diff)
        {
            _customTimerMs = IN_MILLISECONDS;
            sCityLifeCustomActivities.RecoverPending();
            MaintainCustomResidents();
            if (_enable && _startupElapsedMs >= _startupDelaySeconds * IN_MILLISECONDS)
            {
                UpdateSocialResidents();
                UpdateHumanBehaviorResidents();
            }
        }
        else
            _customTimerMs -= diff;
        if (!_enable)
            return;

        if (_startupElapsedMs < _startupDelaySeconds * IN_MILLISECONDS)
        {
            _startupElapsedMs += diff;
            return;
        }

        if (_timerMs > diff)
        {
            _timerMs -= diff;
            return;
        }

        _timerMs = _tickSeconds * IN_MILLISECONDS;
        MaintainPopulation();
        MaintainResidents();
    }

    void Manager::PrintStatus(ChatHandler* handler) const
    {
        uint32 startupTarget = _startupDelaySeconds * IN_MILLISECONDS;
        uint32 startupLeft = _startupElapsedMs < startupTarget ?
            (startupTarget - _startupElapsedMs + 999) / 1000 : 0;
        handler->PSendSysMessage(
            "CityLife: enabled={} database={} startup={}s residents={}/{} time={}pct hubs={}.",
            _enable ? 1 : 0, _databaseReady ? "ready" : "missing", startupLeft,
            _residents.size(), _maxTotalPopulation, CurrentTimeMultiplier(), _hubs.size());
        for (Hub const& hub : _hubs)
        {
            handler->PSendSysMessage("{} [{} / {}] level {}-{} base={} target={} current={} spots={} priority={}",
                hub.Name, TeamName(hub.Team),
                    (hub.Custom == CustomRole::Fishing ? "fishing" :
                        (hub.Custom != CustomRole::None ? "custom" : "city")), hub.MinLevel, hub.MaxLevel,
                hub.ConfiguredPopulation,
                TargetPopulation(hub), CountResidents(hub.Id), hub.Spots.size(), hub.Priority);
        }
    }

    void Manager::PrintRaceDistribution(ChatHandler* handler, Hub const* hub)
    {
        struct RaceCounts
        {
            uint32 Residents = 0;
            uint32 Eligible = 0;
        };

        std::map<uint8, RaceCounts> counts;
        uint32 residentTotal = 0;
        for (Resident const& resident : _residents)
        {
            if (hub && resident.HubId != hub->Id)
                continue;
            ++counts[resident.Bot.Race].Residents;
            ++residentTotal;
        }

        std::unordered_set<uint32> eligibleGuids;
        for (Hub const& candidateHub : _hubs)
        {
            if (hub ? candidateHub.Id != hub->Id : !candidateHub.Enabled || candidateHub.Spots.empty())
                continue;
            for (BotCandidate const& candidate : LoadCandidates(candidateHub, false))
                if (eligibleGuids.insert(candidate.GuidLow).second)
                    ++counts[candidate.Race].Eligible;
        }

        handler->PSendSysMessage("CityLife races: scope={} residents={} eligible={} (before QueryLimit={}).",
            hub ? hub->Name : "all", residentTotal, eligibleGuids.size(), _botQueryLimit);
        handler->PSendSysMessage(hub ?
            "Eligible = online, unreserved bots matching this hub's faction, level and safety filters." :
            "Eligible = unique online, unreserved bots matching any enabled hub with spots; no duplicate bots.");
        for (auto const& [race, count] : counts)
        {
            double residentPct = residentTotal ? 100.0 * count.Residents / residentTotal : 0.0;
            double eligiblePct = eligibleGuids.empty() ? 0.0 : 100.0 * count.Eligible / eligibleGuids.size();
            handler->PSendSysMessage("{} (race {}): residents={} ({:.1f}pct) eligible={} ({:.1f}pct).",
                RaceName(race), static_cast<uint32>(race), count.Residents, residentPct, count.Eligible, eligiblePct);
        }
        handler->PSendSysMessage("CityLife selects from eligible bots without a race preference or race balancing.");
    }

    void Manager::PrintHelp(ChatHandler* handler) const
    {
        handler->PSendSysMessage("CityLife commands:");
        handler->PSendSysMessage(".citylife status");
        handler->PSendSysMessage(".citylife races [hub|all]");
        handler->PSendSysMessage(".citylife reload");
        handler->PSendSysMessage(".citylife hub list");
        handler->PSendSysMessage(
            ".citylife hub add <name> <alliance|horde|any> <minLevel> <maxLevel> <population> [priority]");
        handler->PSendSysMessage(".citylife hub population <name> <count>");
        handler->PSendSysMessage(".citylife hub enable|disable <name>");
        handler->PSendSysMessage(".citylife spot list <hub>");
        handler->PSendSysMessage(".citylife spot add <hub> <name> <category> [weight] [radius]");
        handler->PSendSysMessage(".citylife spot delete <hub> <name>");
    }

    bool Manager::HandleHubCommand(ChatHandler* handler, std::vector<std::string> const& args)
    {
        if (args.size() < 2)
            return false;
        std::string operation = Lower(args[1]);
        if (operation == "list")
        {
            PrintStatus(handler);
            return true;
        }

        if (operation == "add")
        {
            if (args.size() < 7 || !handler->GetSession() || !handler->GetSession()->GetPlayer())
                return false;
            TeamSide team;
            uint32 minLevel;
            uint32 maxLevel;
            uint32 population;
            uint32 priority = 100;
            if (!ParseTeam(args[3], team) || !ParseUInt(args[4], minLevel) ||
                !ParseUInt(args[5], maxLevel) || !ParseUInt(args[6], population) ||
                (args.size() > 7 && !ParseUInt(args[7], priority)) || minLevel > maxLevel || maxLevel > 80)
            {
                handler->PSendSysMessage("CityLife: invalid team, level, population or priority.");
                return true;
            }

            Player* gm = handler->GetSession()->GetPlayer();
            std::string name = args[2];
            WorldDatabase.EscapeString(name);
            WorldDatabase.DirectExecute(
                "INSERT INTO city_life_hub "
                "(name,enabled,team,min_level,max_level,map_id,default_population,priority) "
                "VALUES ('{}',1,{},{},{},{},{},{}) ON DUPLICATE KEY UPDATE enabled=1,team=VALUES(team),"
                "min_level=VALUES(min_level),max_level=VALUES(max_level),map_id=VALUES(map_id),"
                "default_population=VALUES(default_population),priority=VALUES(priority)",
                name, static_cast<uint32>(team), minLevel, maxLevel, gm->GetMapId(), population, priority);
            QueryResult result = WorldDatabase.Query("SELECT id FROM city_life_hub WHERE name='{}' LIMIT 1", name);
            if (result)
            {
                uint32 hubId = result->Fetch()[0].Get<uint32>();
                WorldDatabase.DirectExecute(
                    "INSERT INTO city_life_spot (hub_id,name,category,enabled,x,y,z,o,radius,weight) "
                    "SELECT {},'MainSquare','square',1,{},{},{},{},8,100 FROM DUAL "
                    "WHERE NOT EXISTS (SELECT 1 FROM city_life_spot WHERE hub_id={})",
                    hubId, gm->GetPositionX(), gm->GetPositionY(), gm->GetPositionZ(),
                    gm->GetOrientation(), hubId);
            }
            LoadData();
            handler->PSendSysMessage("CityLife: saved hub {} at the GM position.", name);
            return true;
        }

        if ((operation == "enable" || operation == "disable") && args.size() >= 3)
        {
            std::string name = args[2];
            WorldDatabase.EscapeString(name);
            WorldDatabase.DirectExecute("UPDATE city_life_hub SET enabled={} WHERE name='{}'",
                operation == "enable" ? 1 : 0, name);
            LoadData();
            handler->PSendSysMessage(
                "CityLife: {} database flag {}. An explicit config Enable value takes precedence.",
                name, operation == "enable" ? "enabled" : "disabled");
            return true;
        }

        if (operation == "population" && args.size() >= 4)
        {
            uint32 population;
            if (!ParseUInt(args[3], population))
                return false;
            std::string name = args[2];
            WorldDatabase.EscapeString(name);
            WorldDatabase.DirectExecute(
                "UPDATE city_life_hub SET default_population={} WHERE name='{}'", population, name);
            LoadData();
            handler->PSendSysMessage(
                "CityLife: {} database population set to {}. A config override still takes precedence.",
                name, population);
            return true;
        }
        return false;
    }

    bool Manager::HandleSpotCommand(ChatHandler* handler, std::vector<std::string> const& args)
    {
        if (args.size() < 3)
            return false;
        std::string operation = Lower(args[1]);
        Hub* hub = FindHub(args[2]);
        if (!hub)
        {
            handler->PSendSysMessage("CityLife: unknown hub '{}'.", args[2]);
            return true;
        }

        if (operation == "list")
        {
            handler->PSendSysMessage("CityLife spots for {}:", hub->Name);
            for (Spot const& spot : hub->Spots)
                handler->PSendSysMessage("#{} {} [{}] weight={} radius={} ({}, {}, {})",
                    spot.Id, spot.Name, spot.Category, spot.Weight, spot.Radius, spot.X, spot.Y, spot.Z);
            return true;
        }

        if (operation == "add")
        {
            if (args.size() < 5 || !handler->GetSession() || !handler->GetSession()->GetPlayer())
                return false;
            uint32 weight = 100;
            float radius = 4.0f;
            if ((args.size() > 5 && !ParseUInt(args[5], weight)) ||
                (args.size() > 6 && !ParseFloat(args[6], radius)))
                return false;
            weight = std::max<uint32>(1, weight);
            radius = std::clamp(radius, 0.0f, 30.0f);

            Player* gm = handler->GetSession()->GetPlayer();
            std::string spotName = args[3];
            std::string category = args[4];
            WorldDatabase.EscapeString(spotName);
            WorldDatabase.EscapeString(category);
            WorldDatabase.DirectExecute(
                "INSERT INTO city_life_spot (hub_id,name,category,enabled,x,y,z,o,radius,weight) "
                "VALUES ({},'{}','{}',1,{},{},{},{},{},{}) ON DUPLICATE KEY UPDATE category=VALUES(category),"
                "enabled=1,x=VALUES(x),y=VALUES(y),z=VALUES(z),o=VALUES(o),radius=VALUES(radius),"
                "weight=VALUES(weight)",
                hub->Id, spotName, category, gm->GetPositionX(), gm->GetPositionY(), gm->GetPositionZ(),
                gm->GetOrientation(), radius, weight);
            LoadData();
            handler->PSendSysMessage("CityLife: saved {}/{} at the GM position.", hub->Name, spotName);
            return true;
        }

        if (operation == "delete" && args.size() >= 4)
        {
            std::string spotName = args[3];
            WorldDatabase.EscapeString(spotName);
            WorldDatabase.DirectExecute("DELETE FROM city_life_spot WHERE hub_id={} AND name='{}'",
                hub->Id, spotName);
            LoadData();
            handler->PSendSysMessage("CityLife: deleted {}/{}.", hub->Name, spotName);
            return true;
        }
        return false;
    }

    bool Manager::HandleCommand(ChatHandler* handler, std::string const& text)
    {
        std::vector<std::string> args = Tokenize(text);
        if (args.empty() || Lower(args[0]) == "help")
        {
            PrintHelp(handler);
            return true;
        }

        std::string command = Lower(args[0]);
        if (command == "status")
        {
            PrintStatus(handler);
            return true;
        }
        if (command == "races")
        {
            if (args.size() > 2)
            {
                handler->PSendSysMessage("CityLife: usage: .citylife races [hub|all]");
                return true;
            }
            Hub const* hub = nullptr;
            if (args.size() == 2 && Lower(args[1]) != "all")
            {
                hub = FindHub(args[1]);
                if (!hub)
                {
                    handler->PSendSysMessage("CityLife: unknown hub '{}'. Usage: .citylife races [hub|all]", args[1]);
                    return true;
                }
            }
            PrintRaceDistribution(handler, hub);
            return true;
        }
        if (command == "reload")
        {
            for (auto resident = _residents.begin(); resident != _residents.end();)
                if (resident->Custom != CustomRole::None && ReleaseResident(*resident, true))
                    resident = _residents.erase(resident);
                else
                    ++resident;
            if (!_databaseReady || !LoadData())
                handler->PSendSysMessage("CityLife: reload failed; check the database and server log.");
            else
            {
                sCityLifeCustomActivities.LoadData();
                sCityLifeCustomSocial.LoadData();
                sCityLifeCustomBotPool.SyncHubs(EffectiveHubs());
                handler->PSendSysMessage("CityLife: hub, spot and ambient chat data reloaded.");
            }
            return true;
        }
        if (command == "hub" && HandleHubCommand(handler, args))
            return true;
        if (command == "spot" && HandleSpotCommand(handler, args))
            return true;

        PrintHelp(handler);
        return true;
    }
}
