// Inn Room Privacy - a rented inn room is yours alone.
//
// When you rent a room from an innkeeper (vanilla RentRoomScript: the innkeeper's "Bed" property becomes
// player-owned for the rent time) and then walk into that room, every NPC in it who is not your follower is sent out:
//  - The room is measured from the bed: rays are cast from the bed in 36 directions to find the walls, so the room is
//    the space up to the walls (same floor only). Open sides (the Bannered Mare balcony rooms) and doorways count up to
//    the room's own size, capped by fMaxRoomRadius.
//  - Each NPC gets the IRP_KeepAwayPackage (InnRoomPrivacy.esp: sandbox near a seat outside the room) through a quest
//    alias, for fKeepAwayHours game hours (default 7). EvaluatePackage runs at once so they leave right away. Anyone who
//    walks in later while the room is yours is sent out the same way.
//  - Once they are out, the room door (an inner door next to your bed) is closed and locked. It unlocks by itself when
//    you or a follower walk up to it, and locks again behind you. Followers are never locked out.
//  - When the rent runs out, everyone is released and the door gets its own lock state back.
// Followers (teammates, CurrentFollowerFaction), summons and anyone in combat are never touched.
// Version 17:
//  - Renting by sleeping: when you start to sleep (you chose Sleep in the Sleep/Wait menu) in an inn's room bed that is
//    not yours, or in your rented bed while its rent would run out during this sleep, the innkeeper's room price is
//    taken then, before the sleep, and the bed is yours for the rent time. Cancelling the menu costs nothing.
//    (I'm a Customer Dammit rented the bed on click and charged again on getting up after the rent ran out.)
// Version 18: strangers never get into the rented room, also not while you sleep or wait.
//  - How they got in (02:23 test, 8 h sleep in the Bannered Mare): the game runs Sleep/Wait in steps of
//    iSecondsToSleepPerUpdate (900 game seconds). Each step (the player's sleep step, SkyrimSE.exe ID 40485) runs the
//    actors' AI for those 15 minutes (ProcessLists, ID 400315: functions 41304/41305/41307/41367), so everyone's
//    package moves them on. Their packages cover the whole inn: MQ201DelphineSandboxWhiterun is a sandbox "in cell
//    WhiterunBanneredMare", WhiterunMikaelBannererdMarePackage a sandbox within 512 of his editor spot,
//    DefaultSleepPackageAnyTime finds a bed within 1000 units, WhiterunUlfberthHomePackage within 500. The rented room is
//    part of those areas (its open sides join the balcony), so steps put them in it. When the menu closed, six were in
//    the room at once.
//  - Our own keep-away package helped: a sandbox of radius 256 around the waiting spot, and that spot had to be only
//    150 beyond the room edge, so the sandbox reached into the room and its chairs (Elethor sat down on the room's
//    chair 000C9038 after being sent out).
//  Now:
//  - Every sleep/wait step is watched (hook on ID 40485): before the step the place of every stranger in the inn is
//    noted; right after the step, anyone the step put inside the room is put back where they were before the step
//    (off any chair or bed first) and gets the keep-away package, so the next steps take them elsewhere. This happens
//    while the screen is black, step by step, so the room is never seen with a stranger in it. The last step ends
//    before the menu closes; for 1.5 s after it closes the same check runs every frame.
//  - The waiting spot is chosen so the keep-away sandbox (its radius read from IRP_KeepAwayPackage) stays clear of the
//    room, and the room's own chairs can no longer be picked by it.
//  - While you are awake: a stranger walking towards the room who would be inside it within one second is sent away
//    at the edge, before stepping in (also through the open sides).
//  - Quest safety: an NPC in a quest scene is never kept out; it is logged once ("quest scene").
//  - The v17 "move them out after waking" pass is gone.
// Version 19 (10:27-10:36 test, Bannered Mare):
//  - Sent-out strangers were moved by hand in front of you: E90093B6 Citizen and 922985C6 Elite Whiterun Guard were
//    "still in the room 10 s after being sent out" with furniture 00058E79 and were moved to the waiting spot. 00058E79
//    is CommonChair02L on the ground floor (Skyrim.esm REFR at 205,-830,68), 131 units from the waiting spot chair
//    000C8FC0: the keep-away sandbox had already picked it for them and they were walking down to it (sit state
//    normal, so not sitting). The walk from the upstairs room takes longer than 10 s. Now someone sent out is only
//    moved if she has stopped making progress (moved less than 64 units in 20 s) AND you cannot see her (the
//    player's own line-of-sight test, SkyrimSE.exe ID 40520, the one Papyrus HasLOS uses when called on the player).
//    Anyone you can see is never moved: she keeps her package and walks out.
//  - A rent from before version 17 (its end not known) ran out during the sleep and the room was not yours on waking
//    (10:33:56). Now, when a sleep starts in such a rent, it is taken over without charge: the innkeeper's rent timer is
//    started again for RentHours from the sleep start, and the rent is kept yours until then (also if an old timer
//    still ends it).
#include "PCH.h"

#include <SimpleIni.h>
#include <deque>
#include <sstream>

#undef GetObject  // windows.h maps it to GetObjectW

namespace RE
{
	// Not defined in CommonLibSSE-NG. Layout read from SkyrimSE 1.6.1170: SkyrimVM's TESSleepStartEvent sink (vtable
	// ID 217129, ProcessEvent at +0x9C7910) passes the float at +0 and the float at +4 as Papyrus OnSleepStart's
	// afSleepStartTime and afDesiredSleepEndTime (game days).
	struct TESSleepStartEvent
	{
		float sleepStartTime;       // 00
		float desiredSleepEndTime;  // 04
	};
}

SKSEPluginInfo(
	.Version = REL::Version{ 19, 0, 0, 0 },
	.Name = "InnRoomPrivacy"sv,
	.Author = "tonycubed2"sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

namespace
{
	constexpr auto          kPlugin = "InnRoomPrivacy.esp"sv;
	constexpr std::uint32_t kSlots = 24;              // aliases 1..24 in IRP_EvictQuest; alias 0 = "Dest"
	constexpr std::uint32_t kSeatAlias = 25;          // a chair in the room where followers wait
	constexpr std::uint32_t kGuestFirst = 26;         // aliases 26..33: followers kept in the room
	constexpr std::uint32_t kGuests = 8;
	constexpr RE::FormID    kCurrentFollowerFaction = 0x0005C84E;

	// ---------------------------------------------------------------- settings (Data\SKSE\Plugins\InnRoomPrivacy.ini)
	struct Settings
	{
		float roomRadius = 600.0f;     // most the room can reach from the bed, measured flat (walls stop it sooner)
		float minRadius = 250.0f;      // the room always reaches at least this far (unless a wall is closer)
		float floorAbove = 250.0f;     // how far above the bed's floor still counts as the room
		float floorBelow = 100.0f;     // how far below
		float keepAwayHours = 7.0f;    // game hours an NPC stays out
		float unlockDistance = 200.0f; // the door unlocks when you or a follower are this close
		float seatMargin = 150.0f;     // the waiting spot must be at least this far beyond the room edge
		bool  lockDoor = true;
		bool  notify = true;
		bool  rentOnSleep = true;  // sleeping in an inn's room bed rents it (paid when the sleep starts)
		float approachMargin = 150.0f;  // version 18: strangers this close to the room and heading in are stopped at the edge
	} g_set;

	void LoadSettings()
	{
		CSimpleIniA ini;
		ini.SetUnicode();
		if (ini.LoadFile(L"Data\\SKSE\\Plugins\\InnRoomPrivacy.ini") < 0) {
			logger::info("InnRoomPrivacy.ini not found: defaults");
			return;
		}
		auto f = [&](const char* k, float def, float lo, float hi) {
			return std::clamp(static_cast<float>(ini.GetDoubleValue("General", k, def)), lo, hi);
		};
		g_set.roomRadius = f("fMaxRoomRadius", 600.0f, 200.0f, 2000.0f);
		g_set.minRadius = std::min(f("fMinRoomRadius", 250.0f, 100.0f, 2000.0f), g_set.roomRadius);
		g_set.floorAbove = f("fFloorAbove", 250.0f, 50.0f, 1000.0f);
		g_set.floorBelow = f("fFloorBelow", 100.0f, 20.0f, 1000.0f);
		g_set.keepAwayHours = f("fKeepAwayHours", 7.0f, 0.5f, 48.0f);
		g_set.unlockDistance = f("fUnlockDistance", 200.0f, 100.0f, 600.0f);
		g_set.seatMargin = f("fSeatMargin", 150.0f, 0.0f, 2000.0f);
		g_set.lockDoor = ini.GetBoolValue("General", "bLockDoor", true);
		g_set.notify = ini.GetBoolValue("General", "bNotify", true);
		g_set.rentOnSleep = ini.GetBoolValue("General", "bRentOnSleep", true);
		logger::info("settings: radius {}-{}, floor +{}/-{}, keep away {} h, lock door {}, unlock distance {}", g_set.minRadius, g_set.roomRadius,
			g_set.floorAbove, g_set.floorBelow, g_set.keepAwayHours, g_set.lockDoor, g_set.unlockDistance);
		g_set.approachMargin = f("fApproachMargin", 150.0f, 50.0f, 600.0f);
		logger::info("settings: rent the bed when you sleep in it {}, strangers heading in are stopped within {} of the room", g_set.rentOnSleep,
			g_set.approachMargin);
	}

	void Notify(const char* a_msg)
	{
		logger::info("{}", a_msg);
		if (g_set.notify) {
			RE::SendHUDMessage::ShowHUDMessage(a_msg, nullptr, false);
		}
	}

	// ---------------------------------------------------------------- state (kept in the SKSE co-save)
	struct Slot
	{
		RE::FormID actor = 0;
		float      until = 0.0f;  // game days passed
	};
	struct DoorState
	{
		RE::FormID   door = 0;
		bool         saved = false;  // original lock state below is valid
		bool         hadLock = false;
		std::int8_t  level = 0;
		bool         locked = false;
		RE::FormID   key = 0;
		bool         lockedByUs = false;
		bool         ownerSaved = false;  // the door's own owner below is valid; the door belongs to you while rented
		RE::FormID   owner = 0;           // the door's own owner (0 = none on the door: the cell's owner counts)
		bool         notified = false;  // runtime only
	};
	struct State
	{
		RE::FormID bed = 0;
		bool       active = false;  // the player has walked into the room since renting it
		Slot       slots[kSlots]{};
		DoorState  door;
	};

	std::recursive_mutex g_lock;  // version 18: recursive, the sleep-step hook and Tick share helpers
	State            g_st;
	std::atomic_bool g_ready = false;
	bool             g_restartQuest = false;  // a save from before 1.0.8: the quest has no Seat/Guest aliases until it restarts

	RE::TESQuest*   g_quest = nullptr;
	RE::TESFaction* g_evicted = nullptr;
	RE::TESFaction* g_followerFaction = nullptr;
	RE::TESQuest*   g_nffTavern = nullptr;  // Nether's Follower Framework "Follower Tavern" (nwsFollowerTavern)
	RE::TESFaction* g_guestFaction = nullptr;

	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_lastEval;
	// version 19: someone sent out but still in the room: since when, and where she last made progress on her way out
	struct InRoomTrack
	{
		std::chrono::steady_clock::time_point since{};
		std::chrono::steady_clock::time_point progressAt{};
		RE::NiPoint3                          pos{};
		bool                                  toldWalking = false;
		bool                                  toldSeen = false;
	};
	std::unordered_map<RE::FormID, InRoomTrack> g_inSince;
	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_atDoorSince;  // follower waiting outside the door since
	std::unordered_set<RE::FormID> g_loggedStuckAtDoor;  // followers already logged as stuck at the door (20 s)
	std::chrono::steady_clock::time_point g_lastDoorClose{};  // last time a locked door found open was closed again
	std::chrono::steady_clock::time_point                                 g_nextScan{};
	std::unordered_set<std::string>                                       g_said;
	// version 18: where each stranger near the room was at the last check (to see who is walking in)
	struct Seen
	{
		RE::NiPoint3                          pos;
		std::chrono::steady_clock::time_point when;
	};
	std::unordered_map<RE::FormID, Seen> g_lastSeen;

	// Version 17: how long the rent of the bed lasts (co-save record RENT). until = game days passed; 0 = not known
	// (a rent from a save made before version 17). paidByUs: we took the gold for it when a sleep started.
	struct RentState
	{
		RE::FormID bed = 0;
		float      until = 0.0f;
		bool       paidByUs = false;
	};
	RentState                             g_rent;
	// Version 18: from the last sleep/wait step until 1.5 s after the Sleep/Wait menu closed, the room is checked every
	// frame (the screen is still black or fading in). Read by the ticker thread, so atomic (steady_clock ticks).
	std::atomic<std::int64_t> g_skipGuardUntil{ 0 };
	bool SkipGuardOn()
	{
		return std::chrono::steady_clock::now().time_since_epoch().count() < g_skipGuardUntil.load();
	}

	float Now()
	{
		auto* cal = RE::Calendar::GetSingleton();
		return cal ? cal->GetDaysPassed() : 0.0f;
	}

	float FlatDist(const RE::NiPoint3& a, const RE::NiPoint3& b)
	{
		return std::hypot(a.x - b.x, a.y - b.y);
	}

	// ---------------------------------------------------------------- per-room settings (Data\SKSE\Plugins\InnRoomPrivacy_Rooms.ini)
	// One section per rented bed, named "<plugin of the bed>|<bed's ID in that plugin>", e.g. [Skyrim.esm|013D42].
	// The mod writes what it measured into the section each time it measures that room (lines starting with "Measured"),
	// so the file builds up a record of every rented room. Two settings can be set by hand to fix a room:
	//   fMaxRadius = 0          how far the room may reach from the bed (0 = fMaxRoomRadius from InnRoomPrivacy.ini)
	//   sDoor      =            the room door: empty = found by the mod, "none" = no door, or "<plugin>|<ID>"
	//   sArea      =            the room as a box on the bed's floor, two opposite corners in game units: x1,y1,x2,y2
	//                           (read in game with the console: getpos x / getpos y). When set it replaces the measurement:
	//                           for rooms with missing walls, like the Bannered Mare.
	constexpr auto kRoomsIni = L"Data\\SKSE\\Plugins\\InnRoomPrivacy_Rooms.ini";

	struct RoomOverride
	{
		float       maxRadius = 0.0f;
		std::string door;
		bool        hasArea = false;
		float       x1 = 0, y1 = 0, x2 = 0, y2 = 0;  // x1 <= x2, y1 <= y2
	} g_roomOverride;

	std::string FormKey(const RE::TESForm* a_form)
	{
		auto* file = a_form ? a_form->GetFile(0) : nullptr;
		if (!file) {
			return a_form ? std::format("runtime|{:08X}", a_form->GetFormID()) : "";
		}
		const auto local = a_form->GetFormID() & (file->IsLight() ? 0xFFFu : 0xFFFFFFu);
		return std::format("{}|{:06X}", file->GetFilename(), local);
	}

	RE::TESObjectREFR* RefFromKey(const std::string& a_key)
	{
		const auto bar = a_key.find('|');
		if (bar == std::string::npos) {
			return nullptr;
		}
		const auto plugin = a_key.substr(0, bar);
		std::uint32_t id = 0;
		try {
			id = static_cast<std::uint32_t>(std::stoul(a_key.substr(bar + 1), nullptr, 16));
		} catch (...) {
			return nullptr;
		}
		auto* dh = RE::TESDataHandler::GetSingleton();
		auto* form = dh ? dh->LookupForm(id, plugin) : nullptr;
		return form ? form->As<RE::TESObjectREFR>() : nullptr;
	}

	void LoadRoomOverride(RE::TESObjectREFR* a_bed)
	{
		g_roomOverride = {};
		CSimpleIniA ini;
		ini.SetUnicode();
		if (ini.LoadFile(kRoomsIni) < 0) {
			return;
		}
		const auto section = FormKey(a_bed);
		g_roomOverride.maxRadius = std::clamp(static_cast<float>(ini.GetDoubleValue(section.c_str(), "fMaxRadius", 0.0)), 0.0f, 3000.0f);
		g_roomOverride.door = ini.GetValue(section.c_str(), "sDoor", "");
		if (std::string area = ini.GetValue(section.c_str(), "sArea", ""); !area.empty()) {
			float v[4]{};
			int   n = 0;
			std::stringstream ss(area);
			for (std::string part; n < 4 && std::getline(ss, part, ',');) {
				try {
					v[n++] = std::stof(part);
				} catch (...) {
					break;
				}
			}
			if (n == 4) {
				g_roomOverride.hasArea = true;
				g_roomOverride.x1 = std::min(v[0], v[2]), g_roomOverride.x2 = std::max(v[0], v[2]);
				g_roomOverride.y1 = std::min(v[1], v[3]), g_roomOverride.y2 = std::max(v[1], v[3]);
			} else {
				logger::warn("sArea '{}' for [{}] is not four numbers x1,y1,x2,y2: ignored", area, section);
			}
		}
		if (g_roomOverride.maxRadius > 0.0f || !g_roomOverride.door.empty() || g_roomOverride.hasArea) {
			logger::info("room settings for [{}]: max radius {}, door '{}', area {}", section, g_roomOverride.maxRadius, g_roomOverride.door,
				g_roomOverride.hasArea ? std::format("x {:.0f} to {:.0f}, y {:.0f} to {:.0f}", g_roomOverride.x1, g_roomOverride.x2, g_roomOverride.y1, g_roomOverride.y2) : "measured");
		}
	}

	float RoomLimit()
	{
		return g_roomOverride.maxRadius > 0.0f ? g_roomOverride.maxRadius : g_set.roomRadius;
	}

	void SaveRoomMeasurement(RE::TESObjectREFR* a_bed, const std::string& a_box, std::size_t a_squares, float a_farthest, RE::TESObjectREFR* a_door)
	{
		CSimpleIniA ini;
		ini.SetUnicode();
		ini.LoadFile(kRoomsIni);  // a missing file is fine: it is created
		const auto  section = FormKey(a_bed);
		auto*       cell = a_bed->GetParentCell();
		const char* cellName = cell ? cell->GetFormEditorID() : "";
		const char* ed = cellName && *cellName ? cellName : (cell ? cell->GetName() : "");
		ini.SetValue(section.c_str(), "MeasuredCell", ed ? ed : "");
		ini.SetValue(section.c_str(), "MeasuredSquares", std::to_string(a_squares).c_str());
		ini.SetValue(section.c_str(), "MeasuredFarthest", std::format("{:.0f}", a_farthest).c_str());
		ini.SetValue(section.c_str(), "MeasuredBox", a_box.c_str());
		ini.SetValue(section.c_str(), "MeasuredDoor", a_door ? FormKey(a_door).c_str() : "none");
		if (!ini.GetValue(section.c_str(), "fMaxRadius")) {
			ini.SetValue(section.c_str(), "fMaxRadius", "0", "; 0 = use fMaxRoomRadius from InnRoomPrivacy.ini. sDoor: empty = automatic, none, or Plugin.esp|ID");
		}
		if (!ini.GetValue(section.c_str(), "sDoor")) {
			ini.SetValue(section.c_str(), "sDoor", "");
		}
		if (!ini.GetValue(section.c_str(), "sArea")) {
			ini.SetValue(section.c_str(), "sArea", "", "; empty = measured, or two opposite corners x1,y1,x2,y2 (console: getpos x / getpos y)");
		}
		if (ini.SaveFile(kRoomsIni) < 0) {
			logger::warn("could not write InnRoomPrivacy_Rooms.ini");
		}
	}

	// ---------------------------------------------------------------- the room's shape
	// The room is found by walking its floor from the bed. The floor is a grid of kCell-unit squares; starting from the
	// squares under the bed, the walk spreads to each neighbouring square when a short ray between the two square centres
	// is free (both ways) at all three heights. Posts, tables and chairs are walked around; walls, low partitions and
	// closed doors stop it. The room door is always treated as a wall, open or closed. Nothing farther than
	// fMaxRoomRadius from the bed counts. Every square the walk reached is the room.
	constexpr float kCell = 40.0f;
	constexpr float kWalkHeights[] = { 90.0f, 140.0f, 190.0f };

	struct RoomShape
	{
		RE::FormID                       bed = 0;
		RE::NiPoint3                     center;
		std::unordered_set<std::int64_t> cells;
		float                            size = 0.0f;  // farthest reached square from the bed
	} g_room;

	std::int64_t CellKey(int a_x, int a_y)
	{
		return (static_cast<std::int64_t>(a_x) << 32) ^ static_cast<std::uint32_t>(a_y);
	}

	int GridOf(float a_v, float a_origin)
	{
		return static_cast<int>(std::floor((a_v - a_origin) / kCell + 0.5f));
	}

	float RayFree(RE::bhkWorld* a_world, const RE::NiPoint3& a_from, const RE::NiPoint3& a_to)
	{
		const float len = a_from.GetDistance(a_to);
		if (!a_world || len < 1.0f) {
			return len;
		}
		const float      s = RE::bhkWorld::GetWorldScale();
		RE::bhkPickData pick;
		pick.rayInput.from = RE::hkVector4(a_from.x * s, a_from.y * s, a_from.z * s, 0.0f);
		pick.rayInput.to = RE::hkVector4(a_to.x * s, a_to.y * s, a_to.z * s, 0.0f);
		pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
		{
			RE::BSReadLockGuard guard(a_world->worldLock);
			a_world->PickObject(pick);
		}
		return pick.rayOutput.HasHit() ? pick.rayOutput.hitFraction * len : len;
	}

	RE::TESObjectREFR* FindRoomDoor(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell);

	// the room door, with the per-room setting applied
	RE::TESObjectREFR* RoomDoor(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell)
	{
		if (g_roomOverride.door == "none") {
			return nullptr;
		}
		if (!g_roomOverride.door.empty()) {
			if (auto* d = RefFromKey(g_roomOverride.door)) {
				return d;
			}
			logger::warn("sDoor '{}' is not a loaded reference: finding the door automatically", g_roomOverride.door);
		}
		return FindRoomDoor(a_bed, a_cell);
	}

	void MeasureRoom(RE::TESObjectREFR* a_bed)
	{
		auto*      cell = a_bed->GetParentCell();
		auto*      world = cell ? cell->GetbhkWorld() : nullptr;
		const auto bp = a_bed->GetPosition();
		g_room = {};
		g_room.bed = a_bed->GetFormID();
		g_room.center = bp;

		RE::NiPoint3 doorPos{};
		LoadRoomOverride(a_bed);
		auto*        door = cell ? RoomDoor(a_bed, cell) : nullptr;
		if (door) {
			doorPos = door->GetPosition();
		}
		auto centre = [&](int x, int y) { return RE::NiPoint3{ bp.x + x * kCell, bp.y + y * kCell, bp.z }; };
		auto onDoor = [&](const RE::NiPoint3& p) { return door && FlatDist(p, doorPos) < 90.0f; };
		auto open = [&](const RE::NiPoint3& a, const RE::NiPoint3& b) {
			if (!world) {
				return true;
			}
			for (float h : kWalkHeights) {
				const RE::NiPoint3 a2{ a.x, a.y, a.z + h }, b2{ b.x, b.y, b.z + h };
				if (RayFree(world, a2, b2) < kCell - 2.0f || RayFree(world, b2, a2) < kCell - 2.0f) {
					return false;
				}
			}
			return true;
		};

		std::deque<std::pair<int, int>> todo;
		for (int x = -3; x <= 3; ++x) {
			for (int y = -3; y <= 3; ++y) {
				const auto p = centre(x, y);
				if (FlatDist(p, bp) <= 110.0f && !onDoor(p)) {
					g_room.cells.insert(CellKey(x, y));
					todo.emplace_back(x, y);
				}
			}
		}
		constexpr int step[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
		while (!todo.empty()) {
			const auto [x, y] = todo.front();
			todo.pop_front();
			const auto here = centre(x, y);
			for (const auto& st : step) {
				const int  nx = x + st[0], ny = y + st[1];
				const auto there = centre(nx, ny);
				if (FlatDist(there, bp) > RoomLimit() || g_room.cells.contains(CellKey(nx, ny)) || onDoor(there)) {
					continue;
				}
				if (open(here, there)) {
					g_room.cells.insert(CellKey(nx, ny));
					g_room.size = std::max(g_room.size, FlatDist(there, bp));
					todo.emplace_back(nx, ny);
				}
			}
		}
		int minX = 0, maxX = 0, minY = 0, maxY = 0;
		for (auto key : g_room.cells) {
			const int x = static_cast<int>(key >> 32), y = static_cast<int>(static_cast<std::int32_t>(key & 0xFFFFFFFF));
			minX = std::min(minX, x), maxX = std::max(maxX, x), minY = std::min(minY, y), maxY = std::max(maxY, y);
		}
		const auto box = std::format("x {:.0f} to {:.0f}, y {:.0f} to {:.0f}", bp.x + minX * kCell, bp.x + maxX * kCell, bp.y + minY * kCell, bp.y + maxY * kCell);
		logger::info("room around bed {:08X} [{}]: {} floor squares of {:.0f} units ({}), farthest {:.0f} from the bed, door {}{}",
			g_room.bed, FormKey(a_bed), g_room.cells.size(), kCell, box, g_room.size,
			door ? std::format("{:08X} (a wall for the walk)", door->GetFormID()) : "none", world ? "" : " (no physics world: plain circle)");
		SaveRoomMeasurement(a_bed, box, g_room.cells.size(), g_room.size, door);
	}

	// a_extra: the room counts this much bigger (used to keep the waiting spot clear of the room)
	bool InRoom(const RE::NiPoint3& a_bed, const RE::NiPoint3& a_pos, float a_extra = 0.0f)
	{
		const float dz = a_pos.z - a_bed.z;
		if (dz <= -g_set.floorBelow || dz >= g_set.floorAbove) {
			return false;
		}
		if (g_roomOverride.hasArea && g_room.bed) {
			return a_pos.x >= g_roomOverride.x1 - a_extra && a_pos.x <= g_roomOverride.x2 + a_extra && a_pos.y >= g_roomOverride.y1 - a_extra &&
			       a_pos.y <= g_roomOverride.y2 + a_extra;
		}
		const int gx = GridOf(a_pos.x, g_room.center.x), gy = GridOf(a_pos.y, g_room.center.y);
		const int r = static_cast<int>(std::ceil(a_extra / kCell));
		for (int x = -r; x <= r; ++x) {
			for (int y = -r; y <= r; ++y) {
				if (g_room.cells.contains(CellKey(gx + x, gy + y))) {
					return true;
				}
			}
		}
		return false;
	}

	// ---------------------------------------------------------------- finding the rented bed
	// The vanilla innkeeper script: RentRoomScript (on the innkeeper) has property Bed; RentRoom() sets the bed's owner to
	// the player for the rent time, ClearRoom() gives it back to the innkeeper.
	RE::TESObjectREFR* InnkeeperBed(RE::Actor* a_actor)
	{
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
		if (!policy) {
			return nullptr;
		}
		const auto handle = policy->GetHandleForObject(a_actor->GetFormType(), a_actor);
		if (handle == policy->EmptyHandle()) {
			return nullptr;
		}
		RE::BSTSmartPointer<RE::BSScript::Object> obj;
		if (!vm->FindBoundObject(handle, "RentRoomScript", obj) || !obj) {
			return nullptr;
		}
		const auto* var = obj->GetProperty("Bed");
		if (!var || !var->IsObject()) {
			return nullptr;
		}
		const auto bedObj = var->GetObject();
		if (!bedObj) {
			return nullptr;
		}
		return static_cast<RE::TESObjectREFR*>(bedObj->Resolve(static_cast<RE::VMTypeID>(RE::FormType::Reference)));
	}

	// OStim, while a scene uses a bed, makes the bed "private": it sets the bed's owner to its empty faction
	// (OStimEmptyFaction, OStim.esp 0xDED) and puts the old owner back when the scene ends (Thread.cpp, setPrivate /
	// setOwner(furnitureOwner)). Without this the rented bed looked no longer yours as soon as a scene started there: the
	// rental ended and everyone was let back in.
	bool OwnedByOStimScene(RE::TESObjectREFR* a_bed)
	{
		static RE::TESFaction* empty = nullptr;
		static bool            looked = false;
		if (!looked) {
			looked = true;
			if (auto* data = RE::TESDataHandler::GetSingleton()) {
				empty = data->LookupForm<RE::TESFaction>(0xDED, "OStim.esp"sv);
			}
		}
		return empty && a_bed && a_bed->GetOwner() == empty;
	}

	bool RentedByPlayer(RE::TESObjectREFR* a_bed, RE::PlayerCharacter* a_pc)
	{
		if (!a_bed) {
			return false;
		}
		if (a_bed->GetOwner() == a_pc->GetActorBase()) {
			return true;
		}
		// our rented bed, taken over by an OStim scene for now: still yours
		return a_bed->GetFormID() == g_st.bed && OwnedByOStimScene(a_bed);
	}

	RE::TESObjectREFR* FindRentedBed(RE::TESObjectCELL* a_cell, RE::PlayerCharacter* a_pc)
	{
		RE::TESObjectREFR* found = nullptr;
		a_cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* a = r ? r->As<RE::Actor>() : nullptr;
			if (a && a != a_pc && !a->IsDisabled()) {
				auto* bed = InnkeeperBed(a);
				if (bed && bed->GetParentCell() == a_cell && RentedByPlayer(bed, a_pc)) {
					found = bed;
					return RE::BSContainer::ForEachResult::kStop;
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return found;
	}

	// ---------------------------------------------------------------- who is sent out
	// Sex scenes from OStim or SexLab: everyone in one is driven by that mod, so they are never sent out or kept in the
	// room meanwhile.
	// - OStim (standalone, OStim NG) puts everyone in a scene in its excitement faction (OStim.esp 0xD93) for the scene.
	// - SexLab puts everyone in a scene in SexLabAnimatingFaction (SexLab.esm 0xE50F) at rank 1 or 2; when the scene ends
	//   it removes them and then sets rank 0 again (sslActorAlias.UnlockActor), so only rank 1 or more means "in a scene".
	bool InOStimScene(RE::Actor* a)
	{
		static RE::TESFaction* ostim = nullptr;
		static RE::TESFaction* sexlab = nullptr;
		static bool            looked = false;
		if (!looked) {
			looked = true;
			if (auto* data = RE::TESDataHandler::GetSingleton()) {
				ostim = data->LookupForm<RE::TESFaction>(0xD93, "OStim.esp"sv);
				sexlab = data->LookupForm<RE::TESFaction>(0xE50F, "SexLab.esm"sv);
			}
			logger::info("OStim {}, SexLab {}: actors in a scene are left alone", ostim ? "found" : "not installed",
				sexlab ? "found" : "not installed");
		}
		return (ostim && a->IsInFaction(ostim)) || (sexlab && a->GetFactionRank(sexlab, false) >= 1);
	}

	// Everyone who was in an OStim or SexLab scene together with you, this game session (until Skyrim is closed): they may stay in
	// your rented room like your followers, also after the scene is over. Not saved.
	std::unordered_set<RE::FormID> g_partners;

	// ORomance (and ORomance Plus, which keeps the same quest): someone you asked to follow you there is not a game
	// follower (no teammate flag, not in CurrentFollowerFaction). ORomance only puts her in one of its follow aliases of
	// ORomanceQuest (ORomance.esp 0x800): 0 ORomanceFollower (during its dialogue), 2 and 3 ORomanceFollowerLong, and
	// ORomance Plus's 4 ORomanceFollower3 and 6 ORomanceFollower4. Without this she was sent out of the room as a
	// stranger and kept away by the keep-away package, while ORomance's follow package pulled her back to you: she ran
	// off over and over.
	bool IsORomanceFollower(RE::Actor* a)
	{
		static RE::TESQuest* quest = nullptr;
		static bool          looked = false;
		if (!looked) {
			looked = true;
			if (auto* data = RE::TESDataHandler::GetSingleton()) {
				quest = data->LookupForm<RE::TESQuest>(0x800, "ORomance.esp"sv);
			}
			logger::info("ORomance {}: the NPCs it has follow you count as your followers", quest ? "found" : "not installed");
		}
		if (!quest) {
			return false;
		}
		const auto me = a->GetFormID();
		for (const auto& [aliasID, handle] : quest->refAliasMap) {
			if (aliasID != 0 && aliasID != 2 && aliasID != 3 && aliasID != 4 && aliasID != 6) {
				continue;
			}
			if (auto ref = handle.get(); ref && ref->GetFormID() == me) {
				return true;
			}
		}
		return false;
	}

	// Vanilla: after you rent a room the innkeeper walks you to it and says "let me know if you need anything"
	// (quest WIRentRoomWalkTo, Skyrim.esm 0xA3C4B, alias 0 "Innkeeper", package WIRentRoomWalkToInnkeeperPackage).
	// When you got to the room first, she was taken for a stranger: kept out by the locked door and sent away, and the
	// scene kept sending her back. While that quest runs she may come to the room and finish her line.
	bool ShowingYouTheRoom(RE::Actor* a)
	{
		static auto* quest = RE::TESForm::LookupByID<RE::TESQuest>(0xA3C4B);
		if (!quest || !quest->IsEnabled()) {
			return false;
		}
		for (const auto& [aliasID, handle] : quest->refAliasMap) {
			if (aliasID == 0) {
				auto ref = handle.get();
				return ref && ref.get() == a;
			}
		}
		return false;
	}

	bool IsFollower(RE::Actor* a, RE::PlayerCharacter* pc)
	{
		if (a->IsPlayerTeammate()) {
			return true;
		}
		if (IsORomanceFollower(a)) {
			return true;
		}
		// Someone a mod only gave a follow package aimed at you (SkyrimNet's "Follower", unlike its "Companion", is a
		// regular NPC with just a follow package): no teammate flag, no follower faction. The game's AI keeps the actor
		// it follows in the process data (AIProcess::followTarget); when that is you, she is following you.
		if (auto* proc = a->GetActorRuntimeData().currentProcess) {
			RE::NiPointer<RE::TESObjectREFR> target;
			if (proc->followTarget && RE::TESObjectREFR::LookupByHandle(proc->followTarget, target) && target.get() == pc) {
				return true;
			}
		}
		if (g_followerFaction && a->GetFactionRank(g_followerFaction, false) >= 0) {
			return true;
		}
		if (auto cmd = a->GetCommandingActor(); cmd && cmd.get() == pc) {
			return true;  // summons, raised dead
		}
		return false;
	}

	bool IsStranger(RE::Actor* a, RE::PlayerCharacter* pc)
	{
		return a && a != pc && !a->IsDisabled() && !a->IsDead() && a->Is3DLoaded() && !IsFollower(a, pc);
	}

	// ---------------------------------------------------------------- slots (quest aliases + faction)
	void Release(Slot& s)
	{
		if (auto* a = s.actor ? RE::TESForm::LookupByID<RE::Actor>(s.actor) : nullptr) {
			if (g_evicted) {
				a->RemoveFromFaction(g_evicted);
			}
			a->EvaluatePackage(true, false);
			logger::info("released {:08X} {}", s.actor, a->GetName());
		}
		g_lastEval.erase(s.actor);
		s = {};
	}

	std::string PackageText(RE::Actor* a)
	{
		auto* pkg = a->GetCurrentPackage();
		if (!pkg) {
			return "none";
		}
		const char* ed = pkg->GetFormEditorID();
		return std::format("{:08X}{}{}", pkg->GetFormID(), ed && *ed ? " " : "", ed ? ed : "");
	}

	// Can you see her? The player's own line-of-sight test (SkyrimSE.exe 1.6.1170 ID 40520): Papyrus HasLOS (native ID
	// 53829) calls it when the caller is the player. On other game versions the general actor test is used.
	bool PlayerSees(RE::Actor* a)
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc || !a || !a->Is3DLoaded()) {
			return false;
		}
		bool dummy = false;
		if (REL::Module::IsAE()) {
			using func_t = bool (*)(RE::PlayerCharacter*, RE::TESObjectREFR*, bool*);
			static REL::Relocation<func_t> func{ REL::ID(40520) };
			return func(pc, a, &dummy);
		}
		return pc->HasLineOfSight(a, dummy);
	}

	void Evict(RE::Actor* a, float a_now, bool a_moveNow)
	{
		const auto id = a->GetFormID();
		const auto steady = std::chrono::steady_clock::now();
		for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
			auto& s = g_st.slots[slot];
			if (s.actor == id) {
				s.until = a_now + g_set.keepAwayHours / 24.0f;  // came back in: the time starts again
				// The slot (from the co-save) says she is kept out, but the quest alias that gives the keep-away package
				// may no longer hold her (after a load): Elethor walked back in every 30 s on his own package 0002BE18
				// while "in" slot. She is put back into the alias.
				if (auto held = g_quest->GetAliasedRef(slot + 1).get(); held.get() != a) {
					g_quest->ForceRefIntoAlias(slot + 1, a);
					a->EvaluatePackage(true, false);
					logger::info("{:08X} {} was in slot {} but not in its alias (it held {:08X}): put back, package now {}",
						id, a->GetName(), slot + 1, held ? held->GetFormID() : 0, PackageText(a));
				}
				auto [it, fresh] = g_inSince.try_emplace(id, InRoomTrack{ steady, steady, a->GetPosition() });
				auto& tr = it->second;
				if (!fresh && a->GetPosition().GetDistance(tr.pos) >= 64.0f) {
					tr.pos = a->GetPosition();  // she is on her way out
					tr.progressAt = steady;
				}
				const bool stuck = !fresh && steady - tr.progressAt > 20s;
				if (!fresh && !stuck && !tr.toldWalking && steady - tr.since > 10s) {
					tr.toldWalking = true;
					auto furn = a->GetOccupiedFurniture().get();
					logger::info("{:08X} {} still in the room 10 s after being sent out, but walking out (package {}, furniture {:08X}): left to walk",
						id, a->GetName(), PackageText(a), furn ? furn->GetFormID() : 0);
				}
				if (a_moveNow || stuck) {
					const bool seen = PlayerSees(a);
					auto       furn = a->GetOccupiedFurniture().get();
					if (seen) {
						// never moved in front of you: she keeps her package and walks out
						if (!tr.toldSeen) {
							tr.toldSeen = true;
							logger::info("{:08X} {} {}: package {}, furniture {:08X}, sit state {}: you can see her, so she is not moved (she walks out)",
								id, a->GetName(), a_moveNow ? "inside the locked room after the time skip" : "not getting out of the room (no progress for 20 s)",
								PackageText(a), furn ? furn->GetFormID() : 0, static_cast<int>(a->AsActorState()->GetSitSleepState()));
						}
						if (auto le = g_lastEval.find(id); le == g_lastEval.end() || steady - le->second > 3s) {
							a->AddToFaction(g_evicted, 0);
							a->EvaluatePackage(true, false);
							g_lastEval[id] = steady;
						}
						return;
					}
					logger::info("{:08X} {} {}: package {}, in evicted faction {}, furniture {:08X}, in combat {}, AI processing {}; out of your sight",
						id, a->GetName(), a_moveNow ? "inside the locked room after the time skip" : "not getting out of the room (no progress for 20 s)",
						PackageText(a), a->GetFactionRank(g_evicted, false) >= 0, furn ? furn->GetFormID() : 0, a->IsInCombat(),
						a->GetActorRuntimeData().currentProcess ? "yes" : "no");
					if (auto dest = g_quest->GetAliasedRef(0).get()) {
						// Someone sitting (a chair, a bench, a stool...) stays on that furniture: a new package and even a
						// move did not get her off it, so she stayed in the room (reported by Kzuaal). Off it first.
						if (furn && furn.get() != dest.get() && a->AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal) {
							a->StopInteractingQuick(true);
							logger::info("{:08X} {} got up from {:08X} {} first", id, a->GetName(), furn->GetFormID(),
								furn->GetBaseObject() ? furn->GetBaseObject()->GetName() : "");
						}
						a->MoveTo(dest.get());
						a->EvaluatePackage(true, false);
						logger::info("moved {:08X} {} to the waiting spot {:08X} (out of your sight)", id, a->GetName(), dest->GetFormID());
					}
					tr = InRoomTrack{ steady, steady, a->GetPosition() };
					return;
				}
				if (auto le = g_lastEval.find(id); le == g_lastEval.end() || steady - le->second > 3s) {
					a->AddToFaction(g_evicted, 0);
					a->EvaluatePackage(true, false);
					g_lastEval[id] = steady;
				}
				return;
			}
		}
		for (std::uint32_t i = 0; i < kSlots; ++i) {
			auto& s = g_st.slots[i];
			if (s.actor) {
				continue;
			}
			g_quest->ForceRefIntoAlias(i + 1, a);
			a->AddToFaction(g_evicted, 0);
			a->EvaluatePackage(true, false);
			s.actor = id;
			s.until = a_now + g_set.keepAwayHours / 24.0f;
			g_lastEval[id] = steady;
			g_inSince[id] = InRoomTrack{ steady, steady, a->GetPosition() };
			logger::info("sent out {:08X} {} (slot {}); package now {}", id, a->GetName(), i + 1, PackageText(a));
			if (a_moveNow) {
				// The door was locked, so they did not walk in: the game put them here while time passed (Sleep/Wait),
				// following their own schedule. They go straight to the waiting spot instead of walking out past you -
				// version 19: only when you cannot see them; otherwise they walk out.
				if (PlayerSees(a)) {
					logger::info("{:08X} {} was inside the locked room after the time skip: you can see her, so she walks out (not moved)",
						id, a->GetName());
				} else if (auto dest = g_quest->GetAliasedRef(0).get()) {
					a->MoveTo(dest.get());
					a->EvaluatePackage(true, false);
					logger::info("{:08X} {} was inside the locked room (placed there while time passed): moved to the waiting spot {:08X}",
						id, a->GetName(), dest->GetFormID());
				}
			}
			return;
		}
		logger::warn("all {} slots in use, {:08X} {} not sent out", kSlots, id, a->GetName());
	}

	// ---------------------------------------------------------------- where they wait: alias "Dest"
	// The waiting spot must be clearly outside the room: on another floor, or beyond fMaxRoomRadius, or behind a wall and
	// beyond the room's measured size. Never a seat inside the room itself.
	// Version 18: IRP_KeepAwayPackage is a sandbox of radius 256 around the waiting spot (tools/make_esp.py writes it).
	// Before 18 the spot only had to be fSeatMargin (150) beyond the room edge, so the sandbox reached about 100 units
	// into the room, chairs included: people sent out sat down in the room (Elethor on 000C9038) or stayed in it. Now
	// the whole sandbox circle must stay clear of the room, measured flat (on another floor too, as the radius may count
	// flat). Only when no such spot exists in the cell is the old rule used.
	constexpr float kKeepAwayRadius = 256.0f;

	// the room, on any floor (flat test only), made a_extra bigger
	bool NearRoomFlat(const RE::NiPoint3& a_bed, const RE::NiPoint3& a_pos, float a_extra)
	{
		RE::NiPoint3 p = a_pos;
		p.z = a_bed.z;
		return InRoom(a_bed, p, a_extra);
	}

	bool GoodWaitingSpot(RE::TESObjectREFR* a_bed, RE::TESObjectREFR* a_spot, bool a_strict = true)
	{
		const auto  bp = a_bed->GetPosition();
		const auto  p = a_spot->GetPosition();
		if (a_strict) {
			return !NearRoomFlat(bp, p, kKeepAwayRadius + g_set.seatMargin);
		}
		const float dz = p.z - bp.z;
		if (dz <= -g_set.floorBelow || dz >= g_set.floorAbove) {
			return true;
		}
		return !InRoom(bp, p, g_set.seatMargin);  // not in the room, and not within fSeatMargin of it
	}

	RE::TESObjectREFR* PickWaitingSpot(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell, bool a_strict);

	void EnsureDest(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell)
	{
		const auto bedPos = a_bed->GetPosition();
		static bool lastStrict = true;
		if (auto cur = g_quest->GetAliasedRef(0).get();
			cur && cur->GetParentCell() == a_cell && !cur->IsDisabled() && GoodWaitingSpot(a_bed, cur.get(), lastStrict)) {
			if (lastStrict || !PickWaitingSpot(a_bed, a_cell, true)) {
				return;
			}
		}
		auto* pick = PickWaitingSpot(a_bed, a_cell, true);
		lastStrict = pick != nullptr;
		if (!pick) {
			pick = PickWaitingSpot(a_bed, a_cell, false);
			if (pick) {
				logger::warn("no waiting spot in this cell keeps the keep-away area ({:.0f} units around it) clear of the room: using the nearest one outside the room",
					kKeepAwayRadius);
			}
		}
		if (pick) {
			if (auto cur = g_quest->GetAliasedRef(0).get(); cur && cur.get() == pick) {
				return;
			}
			g_quest->ForceRefIntoAlias(0, pick);
			logger::info("waiting spot: {:08X} {} ({:.0f} units from the bed, its keep-away area {} the room)", pick->GetFormID(),
				pick->GetBaseObject()->GetName(), pick->GetPosition().GetDistance(bedPos), lastStrict ? "clear of" : "close to");
			// everyone already sent out walks to the new spot
			for (auto& sl : g_st.slots) {
				if (auto* a = sl.actor ? RE::TESForm::LookupByID<RE::Actor>(sl.actor) : nullptr) {
					a->EvaluatePackage(true, false);
				}
			}
		} else {
			logger::warn("no waiting spot found outside the room in this cell");
		}
	}

	RE::TESObjectREFR* PickWaitingSpot(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell, bool a_strict)
	{
		const auto bedPos = a_bed->GetPosition();
		RE::TESObjectREFR* seat = nullptr;
		RE::TESObjectREFR* anyFurn = nullptr;
		RE::TESObjectREFR* exitDoor = nullptr;
		float              bestSeat = FLT_MAX, bestFurn = FLT_MAX, bestExit = FLT_MAX;
		a_cell->ForEachReference([&](RE::TESObjectREFR* r) {
			if (!r || r->IsDisabled() || r == a_bed) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* base = r->GetBaseObject();
			if (!base) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto*      furn = base->As<RE::TESFurniture>();
			const bool exit = base->Is(RE::FormType::Door) && r->extraList.HasType(RE::ExtraDataType::kTeleport);
			if (!furn && !exit) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (!GoodWaitingSpot(a_bed, r, a_strict)) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const float d = r->GetPosition().GetDistance(bedPos);
			if (furn) {
				if (furn->furnFlags.any(RE::TESFurniture::ActiveMarker::kCanSit) && d < bestSeat) {
					bestSeat = d;
					seat = r;
				} else if (d < bestFurn) {
					bestFurn = d;
					anyFurn = r;
				}
			} else if (d < bestExit) {
				bestExit = d;
				exitDoor = r;
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return seat ? seat : anyFurn ? anyFurn : exitDoor;
	}

	// ---------------------------------------------------------------- the room door
	bool IsBed(RE::TESObjectREFR* r)
	{
		auto* base = r ? r->GetBaseObject() : nullptr;
		auto* furn = base ? base->As<RE::TESFurniture>() : nullptr;
		return furn && furn->furnFlags.any(RE::TESFurniture::ActiveMarker::kCanSleep);
	}

	// An inner door (no load door) on the bed's floor, within fMaxRoomRadius of the bed, and closer to this bed than to any
	// other bed. Measured straight from the bed, not through the room's shape: a post in the room can make the measured
	// edge fall short of the door.
	RE::TESObjectREFR* FindRoomDoor(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell)
	{
		const auto                      bedPos = a_bed->GetPosition();
		std::vector<RE::TESObjectREFR*> doors, beds;
		a_cell->ForEachReference([&](RE::TESObjectREFR* r) {
			if (!r || r->IsDisabled()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* base = r->GetBaseObject();
			if (base && base->Is(RE::FormType::Door) && !r->extraList.HasType(RE::ExtraDataType::kTeleport)) {
				const auto p = r->GetPosition();
				if (std::abs(p.z - bedPos.z) < 150.0f && FlatDist(p, bedPos) < RoomLimit()) {
					doors.push_back(r);
				}
			} else if (r != a_bed && IsBed(r)) {
				beds.push_back(r);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		RE::TESObjectREFR* best = nullptr;
		float              bestD = FLT_MAX;
		for (auto* d : doors) {
			const auto  p = d->GetPosition();
			const float mine = FlatDist(p, bedPos);
			bool        closerToOther = false;
			for (auto* b : beds) {
				const auto bp = b->GetPosition();
				if (std::abs(bp.z - p.z) < 150.0f && FlatDist(bp, p) < mine) {
					closerToOther = true;
					break;
				}
			}
			if (!closerToOther && mine < bestD) {
				bestD = mine;
				best = d;
			}
		}
		return best;
	}

	void LockDoor(RE::TESObjectREFR* a_door)
	{
		auto& ds = g_st.door;
		auto* lock = a_door->GetLock();
		if (!ds.saved) {
			ds.hadLock = lock != nullptr;
			ds.level = lock ? lock->baseLevel : 0;
			ds.locked = lock && lock->IsLocked();
			ds.key = lock && lock->key ? lock->key->GetFormID() : 0;
			ds.saved = true;
		}
		if (ds.locked && !ds.lockedByUs) {
			return;  // the game already keeps it locked: leave it alone
		}
		// The inn's own people own the room door (through the cell's owner) and the game lets owners through a door
		// locked by key. While the room is rented the door belongs to you, so they no longer count as its owners.
		if (!ds.ownerSaved) {
			auto* own = a_door->extraList.GetOwner();
			ds.owner = own ? own->GetFormID() : 0;
			ds.ownerSaved = true;
			auto* cellOwner = a_door->GetParentCell() ? a_door->GetParentCell()->GetOwner() : nullptr;
			if (auto* pcBase = RE::PlayerCharacter::GetSingleton()->GetActorBase()) {
				a_door->extraList.SetOwner(pcBase);
			}
			logger::info("room door now belongs to you (its own owner {:08X} {}, the inn's owner {:08X} {})", ds.owner,
				own ? own->GetName() : "none", cellOwner ? cellOwner->GetFormID() : 0, cellOwner ? cellOwner->GetName() : "none");
		}
		if (!lock) {
			lock = a_door->AddLock();
			if (!lock) {
				return;
			}
		}
		if (RE::BGSOpenCloseForm::GetOpenState(a_door) != RE::BGSOpenCloseForm::OPEN_STATE::kClosed) {
			RE::BGSOpenCloseForm::SetOpenState(a_door, false, false);
		}
		lock->baseLevel = static_cast<std::int8_t>(RE::LOCK_LEVEL::kRequiresKey);
		lock->key = nullptr;
		lock->SetLocked(true);
		a_door->AddLockChange();
		if (!ds.lockedByUs) {
			ds.lockedByUs = true;
			logger::info("room door closed and locked");
			if (!ds.notified) {
				ds.notified = true;
				Notify("Inn Room Privacy: the room door is locked.");
			}
		}
	}

	// (13) The room door was already locked when the room was rented: by the game, a quest script or another mod (a
	// Novice lock on the Bannered Mare's upstairs room door, which has no lock in Skyrim.esm). Before 13 the mod left
	// such a lock alone, so you were locked out of the room you had paid for. Now the lock is taken over like our own:
	// its state is saved, the door opens when you or a follower walk up to it, and it gets that state back when the
	// rental ends.
	void TakeOverLockedDoor(RE::TESObjectREFR* a_door)
	{
		auto& ds = g_st.door;
		auto* lock = a_door->GetLock();
		if (!lock || !lock->IsLocked() || ds.lockedByUs) {
			return;
		}
		if (!ds.saved) {
			ds.hadLock = true;
			ds.level = lock->baseLevel;
			ds.locked = true;
			ds.key = lock->key ? lock->key->GetFormID() : 0;
			ds.saved = true;
		}
		if (!ds.ownerSaved) {
			auto* own = a_door->extraList.GetOwner();
			ds.owner = own ? own->GetFormID() : 0;
			ds.ownerSaved = true;
			if (auto* pcBase = RE::PlayerCharacter::GetSingleton()->GetActorBase()) {
				a_door->extraList.SetOwner(pcBase);
			}
		}
		ds.lockedByUs = true;
		logger::info("room door {:08X} was already locked (level {}, key {:08X}) by the game or another mod: it now opens for you while the room is rented",
			a_door->GetFormID(), static_cast<int>(lock->baseLevel), lock->key ? lock->key->GetFormID() : 0);
	}

	void UnlockDoor(RE::TESObjectREFR* a_door)
	{
		if (auto* lock = a_door->GetLock()) {
			lock->SetLocked(false);
			a_door->AddLockChange();
		}
		g_st.door.lockedByUs = false;
	}

	void RestoreDoor()
	{
		auto& ds = g_st.door;
		if (ds.ownerSaved) {
			if (auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(ds.door)) {
				if (ds.owner) {
					door->extraList.SetOwner(RE::TESForm::LookupByID(ds.owner));
				} else {
					door->extraList.RemoveByType(RE::ExtraDataType::kOwnership);
				}
				logger::info("room door given back to its owner {:08X}", ds.owner);
			}
		}
		if (ds.saved) {
			if (auto* door = RE::TESForm::LookupByID<RE::TESObjectREFR>(ds.door)) {
				if (auto* lock = door->GetLock()) {
					lock->baseLevel = ds.level;
					lock->key = ds.key ? RE::TESForm::LookupByID<RE::TESKey>(ds.key) : nullptr;
					lock->SetLocked(ds.locked);
					door->AddLockChange();
				}
			}
		}
		ds = {};
	}

	// Who came through the locked door: every NPC near it, whether the game counts them as the door's owner, and what
	// they are doing. Logged when the door is found open while locked, or a stranger is found inside it.
	void LogAtDoor(RE::TESObjectREFR* a_door, const char* a_what)
	{
		auto* cell = a_door->GetParentCell();
		auto* own = a_door->GetOwner();
		auto* lock = a_door->GetLock();
		logger::info("{}: door {:08X} owner {:08X} {}, lock {} level {}", a_what, a_door->GetFormID(), own ? own->GetFormID() : 0,
			own ? own->GetName() : "none", lock && lock->IsLocked() ? "locked" : "unlocked", lock ? static_cast<int>(lock->baseLevel) : -1);
		if (!cell) {
			return;
		}
		const auto dp = a_door->GetPosition();
		auto*      pc = RE::PlayerCharacter::GetSingleton();
		cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* a = r ? r->As<RE::Actor>() : nullptr;
			if (!a || a == pc || a->IsDead()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const float d = a->GetPosition().GetDistance(dp);
			if (d < 400.0f) {
				logger::info("   {:08X} {}: {:.0f} units from the door, owner of the door {}, follower {}, package {}", a->GetFormID(),
					a->GetName(), d, a_door->IsAnOwner(a, true, false), IsFollower(a, pc), PackageText(a));
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	void ReleaseAllGuests();

	void EndRental(const char* a_why)
	{
		for (auto& s : g_st.slots) {
			if (s.actor) {
				Release(s);
			}
		}
		RestoreDoor();
		ReleaseAllGuests();
		if (g_st.active) {
			Notify("Inn Room Privacy: your room rental is over.");
		}
		logger::info("rental of bed {:08X} ended ({})", g_st.bed, a_why);
		if (g_rent.bed == g_st.bed) {
			g_rent = {};
		}
		g_st.bed = 0;
		g_st.active = false;
		g_room = {};
		g_said.clear();
	}

	// once per NPC and reason, so the log shows why someone in the room was not sent out
	void Why(RE::Actor* a, const char* a_reason)
	{
		auto key = std::format("{:08X}|{}", a->GetFormID(), a_reason);
		if (g_said.insert(key).second) {
			logger::info("in the room, not sent out: {:08X} {} ({})", a->GetFormID(), a->GetName(), a_reason);
		}
	}

	// ---------------------------------------------------------------- followers stay in the room
	// While you are in the room and not at its door, your followers are kept in it: each gets IRP_GuestPackage, a sandbox
	// around alias "Seat" (the chair in the room farthest from the bed; the bed itself when the room has no chair), so
	// they sit there or stay near it instead of standing at your bed or wandering out. A follower driven by another
	// mod's own package (Sleep In Bed sending her to bed, or to close the door) is left alone. Everyone is released
	// when you walk to the door or leave the room.
	// Only a sleep package counts as another mod taking a follower over (Sleep In Bed sending her to bed).
	// 1.0.18 and before also counted every package made in game: the game's own "movement blocked" package (a follower
	// outside the locked door who can't get in) and CHIM's short packages. Each time, she was let go: Herika stayed
	// outside, and Willow, let go, followed Nether's Follower Framework's package out of the room. A made-in-game package
	// runs ahead of ours anyway, and when it ends she goes back to our package by herself, so there is no need to let go.
	bool DrivenByOtherMod(RE::Actor* a)
	{
		auto* pkg = a->GetCurrentPackage();
		return pkg && pkg->packData.packType == RE::PACKAGE_TYPE::kSleep;
	}

	bool MovementBlocked(RE::Actor* a)
	{
		auto* pkg = a->GetCurrentPackage();
		return pkg && pkg->packData.packType == RE::PACKAGE_TYPE::kMovementBlocked;
	}

	bool IsBed(RE::TESObjectREFR* r);

	// lying down, or getting into or out of a bed
	bool InBed(RE::Actor* a)
	{
		const auto state = a->AsActorState()->GetSitSleepState();
		if (state == RE::SIT_SLEEP_STATE::kNormal) {
			return false;
		}
		// Sit/sleep states 1-4 are sitting, 5-8 are sleeping. A follower sitting down in the room's chair has no
		// furniture yet for a moment; that counted as "in bed" and she was let go for good (Willow, then gone after a sleep).
		auto furn = a->GetOccupiedFurniture().get();
		if (!furn) {
			return state >= RE::SIT_SLEEP_STATE::kWantToSleep;
		}
		return IsBed(furn.get());
	}

	// followers another mod took over (Sleep In Bed, CHIM, a follower framework): left alone
	std::unordered_set<RE::FormID> g_handsOff;
	// ...and for a while after that mod's package ends. CHIM and Nether's Follower Framework hand out short packages
	// every few seconds; grabbing the follower back each time they ended made her flip between the two every 1-3 s
	// (Herika, Inigo: 28 switches in two minutes), each time re-running her AI and unlocking the door "for a follower
	// coming in". Now she is grabbed back only after 30 s with no other mod's package.
	constexpr auto                                                        kHandsOffHold = std::chrono::seconds(30);
	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_handsOffUntil;

	void PickSeat(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell)
	{
		const auto         bedPos = a_bed->GetPosition();
		RE::TESObjectREFR* seat = nullptr;
		float              best = -1.0f;
		a_cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* base = r && !r->IsDisabled() && r != a_bed ? r->GetBaseObject() : nullptr;
			auto* furn = base ? base->As<RE::TESFurniture>() : nullptr;
			if (furn && furn->furnFlags.any(RE::TESFurniture::ActiveMarker::kCanSit) && !furn->furnFlags.any(RE::TESFurniture::ActiveMarker::kCanSleep) &&
				InRoom(bedPos, r->GetPosition())) {
				const float d = FlatDist(bedPos, r->GetPosition());
				if (d > best) {
					best = d;
					seat = r;
				}
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		g_quest->ForceRefIntoAlias(kSeatAlias, seat ? seat : a_bed);
		if (seat) {
			logger::info("followers wait at {:08X} {} in the room ({:.0f} units from the bed)", seat->GetFormID(), seat->GetBaseObject()->GetName(), best);
		} else {
			logger::info("no chair in the room: followers wait near the bed");
		}
	}

	void ReleaseGuest(RE::Actor* a, bool a_evaluate, const char* a_why)
	{
		a->RemoveFromFaction(g_guestFaction);
		if (a_evaluate) {
			a->EvaluatePackage(true, false);
		}
		logger::info("follower {:08X} {} no longer kept in the room ({})", a->GetFormID(), a->GetName(), a_why);
	}

	void UpdateGuests(const std::vector<RE::Actor*>& a_followers, bool a_keep)
	{
		// Followers in a bed, or on Sleep In Bed's way to one, are never touched: re-running their AI pulls them out
		// of bed. Every other follower is kept in the room also while you lie in bed: when you sleep, the game puts
		// each NPC where her package wants her for the new time, and Nether's Follower Framework's package
		// (nwsFollowerBoxPackPKG, anywhere within 2048 units) put Willow outside the room.
		// Who is hands-off is decided again every half second, so a follower who leaves a bed is kept again.
		g_handsOff.clear();
		std::unordered_set<RE::FormID> want;
		const auto                     now = std::chrono::steady_clock::now();
		if (a_keep) {
			for (auto* f : a_followers) {
				const auto id = f->GetFormID();
				if (DrivenByOtherMod(f) || InBed(f) || InOStimScene(f)) {
					g_handsOffUntil[id] = now + kHandsOffHold;
					g_handsOff.insert(id);
				} else if (auto it = g_handsOffUntil.find(id); it != g_handsOffUntil.end()) {
					// 1.0.17 also grabbed her back at once when she stood outside the room; the other mods' packages put her
					// just outside it (the room's own chair is outside the room's area box), so the switching went on.
					if (now < it->second) {
						g_handsOff.insert(id);  // other mod's package just ended: leave her be for now
					} else {
						g_handsOffUntil.erase(it);
					}
				}
				if (!g_handsOff.contains(id)) {
					want.insert(id);
				}
			}
		} else {
			g_handsOffUntil.clear();
		}
		std::unordered_set<RE::FormID> have;
		std::vector<std::uint32_t>     freeAliases;
		for (std::uint32_t i = 0; i < kGuests; ++i) {
			const std::uint32_t alias = kGuestFirst + i;
			auto                ref = g_quest->GetAliasedRef(alias).get();
			auto*               a = ref ? ref->As<RE::Actor>() : nullptr;
			if (a && a->GetFactionRank(g_guestFaction, false) >= 0) {
				if (want.contains(a->GetFormID())) {
					have.insert(a->GetFormID());
					continue;
				}
				const bool other = g_handsOff.contains(a->GetFormID());
				ReleaseGuest(a, !other && !InBed(a), other ? "another mod's package took over, or she is in bed" : "you are at the door or out of the room");
			}
			freeAliases.push_back(alias);
		}
		for (auto* f : a_followers) {
			if (!want.contains(f->GetFormID()) || have.contains(f->GetFormID())) {
				continue;
			}
			if (freeAliases.empty()) {
				break;
			}
			const auto alias = freeAliases.back();
			freeAliases.pop_back();
			g_quest->ForceRefIntoAlias(alias, f);
			f->AddToFaction(g_guestFaction, 0);
			f->EvaluatePackage(true, false);
			logger::info("follower {:08X} {} kept in the room; package now {}", f->GetFormID(), f->GetName(), PackageText(f));
		}
	}

	void ReleaseAllGuests()
	{
		if (!g_quest || !g_guestFaction) {
			return;
		}
		for (std::uint32_t i = 0; i < kGuests; ++i) {
			auto ref = g_quest->GetAliasedRef(kGuestFirst + i).get();
			if (auto* a = ref ? ref->As<RE::Actor>() : nullptr; a && a->GetFactionRank(g_guestFaction, false) >= 0) {
				ReleaseGuest(a, true, "rental over");
			}
		}
	}

	// ---------------------------------------------------------------- version 18: who may be in the room
	// nullptr: a stranger, who must stay out. Otherwise the reason she may be there.
	const char* AllowedInRoom(RE::Actor* a, RE::PlayerCharacter* pc, RE::TESObjectREFR* a_bed)
	{
		if (ShowingYouTheRoom(a)) {
			return "the innkeeper showing you your room - left alone";
		}
		if (IsFollower(a, pc)) {
			return "follower - stays";
		}
		if (InOStimScene(a)) {
			return "in an OStim or SexLab scene - left alone";
		}
		if (g_partners.contains(a->GetFormID())) {
			return "your OStim or SexLab partner this game session - stays";
		}
		if (a->IsInCombat()) {
			return "in combat - left alone";
		}
		// A quest scene (a scene of a quest that has a quest type: main, side, guild, Daedric, misc...) may need her
		// here: never kept out. Ambient town scenes belong to quests without a type and do not count.
		if (auto* scene = a->GetCurrentScene(); scene && scene->parentQuest && scene->parentQuest->GetType() != RE::QUEST_DATA::Type::kNone) {
			static std::unordered_set<std::string> said;
			const auto key = std::format("{:08X}|{:08X}", a->GetFormID(), scene->GetFormID());
			if (said.insert(key).second) {
				logger::info("{:08X} {} is in quest scene {:08X} {} of quest {:08X} {}: left alone in your room so the quest is not broken",
					a->GetFormID(), a->GetName(), scene->GetFormID(), scene->GetFormEditorID(), scene->parentQuest->GetFormID(),
					scene->parentQuest->GetFormEditorID());
			}
			return "in a quest scene - left alone";
		}
		// sitting or lying on something outside the room (the bed next door): not in our room
		if (auto furn = a->GetOccupiedFurniture().get(); furn && IsBed(furn.get()) && furn.get() != a_bed && !InRoom(a_bed->GetPosition(), furn->GetPosition())) {
			return "lying in another bed outside the room";
		}
		return nullptr;
	}

	// Gives a stranger the keep-away package (one of the slots) without moving her. Version 18: used for those the
	// time skip put in the room (after putting them back) and for those about to walk in.
	bool KeepAway(RE::Actor* a, float a_now, const char* a_why)
	{
		const auto id = a->GetFormID();
		const auto steady = std::chrono::steady_clock::now();
		for (std::uint32_t slot = 0; slot < kSlots; ++slot) {
			auto& s = g_st.slots[slot];
			if (s.actor != id) {
				continue;
			}
			s.until = a_now + g_set.keepAwayHours / 24.0f;
			if (auto held = g_quest->GetAliasedRef(slot + 1).get(); held.get() != a) {
				g_quest->ForceRefIntoAlias(slot + 1, a);
				g_lastEval.erase(id);
			}
			if (auto le = g_lastEval.find(id); le == g_lastEval.end() || steady - le->second > 3s) {
				a->AddToFaction(g_evicted, 0);
				a->EvaluatePackage(true, false);
				g_lastEval[id] = steady;
			}
			return true;
		}
		for (std::uint32_t i = 0; i < kSlots; ++i) {
			auto& s = g_st.slots[i];
			if (s.actor) {
				continue;
			}
			g_quest->ForceRefIntoAlias(i + 1, a);
			a->AddToFaction(g_evicted, 0);
			a->EvaluatePackage(true, false);
			s.actor = id;
			s.until = a_now + g_set.keepAwayHours / 24.0f;
			g_lastEval[id] = steady;
			logger::info("sent away {:08X} {} (slot {}, {}); package now {}", id, a->GetName(), i + 1, a_why, PackageText(a));
			return true;
		}
		logger::warn("all {} slots in use, {:08X} {} not given the keep-away package", kSlots, id, a->GetName());
		return false;
	}

	// TESObjectREFR::MoveTo_Impl (as CommonLib's MoveToNearestNavmesh uses it): the actor to a point in her own cell.
	void MoveToPoint(RE::Actor* a, const RE::NiPoint3& a_pos)
	{
		using func_t = void(RE::TESObjectREFR*, const RE::ObjectRefHandle&, RE::TESObjectCELL*, RE::TESWorldSpace*, const RE::NiPoint3&, const RE::NiPoint3&);
		static REL::Relocation<func_t> func{ RELOCATION_ID(56227, 56626) };
		const auto handle = a->CreateRefHandle();
		func(a, handle, a->GetParentCell(), a->GetWorldspace(), a_pos, a->GetAngle());
	}

	// ---------------------------------------------------------------- version 18: the time skip (Sleep/Wait)
	// The game runs a sleep or wait in steps: the player's sleep step (ID 40485, called from PlayerCharacter::Update
	// while player +0xBE1 bit 2 is set, and from SleepWaitMenu) passes iSecondsToSleepPerUpdate game seconds to the
	// actors' AI (ProcessLists functions 41304, 41305, 41307, 41367 with that time). That is where strangers' packages put
	// them in the room. Each step is wrapped: before it, the places of the strangers outside the room are noted; after
	// it, anyone now in the room is put back where she was before the step and given the keep-away package.
	std::unordered_map<RE::FormID, RE::NiPoint3> g_skipPrev;  // strangers' last place outside the room
	std::unordered_map<RE::FormID, int>          g_skipKept;  // how often each was put back this skip
	std::uint32_t                                g_skipSteps = 0;
	bool                                         g_skipActive = false;

	bool SkipRoom(RE::PlayerCharacter* pc, RE::TESObjectREFR*& a_bed, RE::TESObjectCELL*& a_cell)
	{
		if (!g_ready || !g_quest || !g_evicted || !g_st.bed) {
			return false;
		}
		a_cell = pc->GetParentCell();
		if (!a_cell || !a_cell->IsInteriorCell()) {
			return false;
		}
		a_bed = RE::TESForm::LookupByID<RE::TESObjectREFR>(g_st.bed);
		if (!a_bed || a_bed->GetParentCell() != a_cell || !RentedByPlayer(a_bed, pc)) {
			return false;
		}
		if (g_room.bed != a_bed->GetFormID()) {
			MeasureRoom(a_bed);
			PickSeat(a_bed, a_cell);
		}
		return true;
	}

	void GuardRoom(const char* a_when, bool a_fromStep = false)
	{
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc) {
			return;
		}
		std::scoped_lock   lk(g_lock);
		RE::TESObjectREFR* bed = nullptr;
		RE::TESObjectCELL* cell = nullptr;
		if (!SkipRoom(pc, bed, cell)) {
			return;
		}
		if (!g_skipActive) {
			if (!a_fromStep) {
				return;  // checks after the menu closed only follow a watched sleep/wait
			}
			g_skipActive = true;
			g_skipSteps = 0;
			g_skipPrev.clear();
			g_skipKept.clear();
			logger::info("time passes (Sleep/Wait) with your rented room {:08X} in this inn: every step is watched, no stranger is let into the room",
				bed->GetFormID());
		}
		EnsureDest(bed, cell);
		const auto  bedPos = bed->GetPosition();
		const float now = Now();
		auto        dest = g_quest->GetAliasedRef(0).get();
		cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* a = r ? r->As<RE::Actor>() : nullptr;
			if (!a || a == pc || a->IsDisabled() || a->IsDead() || !a->Is3DLoaded()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto id = a->GetFormID();
			const auto pos = a->GetPosition();
			if (!InRoom(bedPos, pos)) {
				g_skipPrev[id] = pos;
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (const char* why = AllowedInRoom(a, pc, bed)) {
				Why(a, why);
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto        furn = a->GetOccupiedFurniture().get();
			const auto  pkg = PackageText(a);
			const auto  furnId = furn ? furn->GetFormID() : 0;
			const char* furnName = furn && furn->GetBaseObject() ? furn->GetBaseObject()->GetName() : "";
			if (a->AsActorState()->GetSitSleepState() != RE::SIT_SLEEP_STATE::kNormal) {
				a->StopInteractingQuick(true);
			}
			const char*  where = nullptr;
			RE::NiPoint3 back{};
			if (auto it = g_skipPrev.find(id); it != g_skipPrev.end()) {
				back = it->second;
				MoveToPoint(a, back);
				where = "where she was before";
			} else if (dest) {
				back = dest->GetPosition();
				a->MoveTo(dest.get());
				where = "to the waiting spot (she was not seen outside the room before)";
			}
			KeepAway(a, now, "the time skip put her in the room");
			if (int& n = g_skipKept[id]; n++ < 3) {
				logger::info("{} {}: {:08X} {} was in the room (at {:.0f},{:.0f},{:.0f}, furniture {:08X} {}, package {}) - {} {} ({:.0f},{:.0f},{:.0f})",
					a_when, g_skipSteps, id, a->GetName(), pos.x, pos.y, pos.z, furnId, furnName, pkg, where ? "put back" : "NOT moved (no place known)",
					where ? where : "", back.x, back.y, back.z);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	void EndSkip()
	{
		if (!g_skipActive) {
			return;
		}
		std::string who;
		for (const auto& [id, n] : g_skipKept) {
			auto* a = RE::TESForm::LookupByID<RE::Actor>(id);
			who += std::format("{}{:08X} {} x{}", who.empty() ? "" : ", ", id, a ? a->GetName() : "?", n);
		}
		logger::info("time skip over: {} steps watched; kept out of the room: {}", g_skipSteps, who.empty() ? "nobody tried to get in" : who);
		g_skipActive = false;
		g_skipPrev.clear();
		g_skipKept.clear();
	}

	using SleepStep_t = void (*)(RE::Actor*);
	SleepStep_t g_sleepStep = nullptr;

	void SleepStepHook(RE::Actor* a_actor)
	{
		const bool player = a_actor && a_actor->IsPlayerRef() && g_ready;
		if (player) {
			GuardRoom("before sleep/wait step", true);  // also catches what the frame before the step moved
		}
		g_sleepStep(a_actor);
		if (player) {
			{
				std::scoped_lock lk(g_lock);
				++g_skipSteps;
			}
			GuardRoom("after sleep/wait step", true);
			if (g_skipActive) {
				g_skipGuardUntil = (std::chrono::steady_clock::now() + 1500ms).time_since_epoch().count();
			}
		}
	}

	// Detour at the start of the player's sleep step (ID 40485). Its first 15 bytes (mov [rsp+10],rbx; mov [rsp+18],rsi;
	// push rdi; sub rsp,50) have no relative addresses, so they are copied into a stub that jumps back to +15.
	void InstallSleepStepHook()
	{
		const REL::Relocation<std::uintptr_t> fn{ RELOCATION_ID(39410, 40485) };
		const auto                            addr = fn.address();
		constexpr std::uint8_t                expect[15] = { 0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x50 };
		if (std::memcmp(reinterpret_cast<const void*>(addr), expect, sizeof(expect)) != 0) {
			const auto* b = reinterpret_cast<const std::uint8_t*>(addr);
			logger::error("sleep step (ID 40485) does not start with the vanilla bytes ({:02X} {:02X} {:02X} {:02X} {:02X}...): another mod hooked it or this "
						  "is another game version. Strangers can get into the room while you sleep or wait.",
				b[0], b[1], b[2], b[3], b[4]);
			return;
		}
		auto& tramp = SKSE::GetTrampoline();
		auto* stub = static_cast<std::uint8_t*>(tramp.allocate(15 + 14));
		std::memcpy(stub, reinterpret_cast<const void*>(addr), 15);
		stub[15] = 0xFF;  // jmp qword ptr [rip+0]
		stub[16] = 0x25;
		const std::uint32_t zero = 0;
		std::memcpy(stub + 17, &zero, 4);
		const std::uint64_t back = addr + 15;
		std::memcpy(stub + 21, &back, 8);
		g_sleepStep = reinterpret_cast<SleepStep_t>(stub);
		tramp.write_branch<5>(addr, reinterpret_cast<std::uintptr_t>(&SleepStepHook));
		logger::info("sleep/wait step hooked (SkyrimSE.exe+{:X}): strangers are kept out of the room while time passes", addr - REL::Module::get().base());
	}

	// ---------------------------------------------------------------- every half second

	// ---------------------------------------------------------------- version 17: the rent is paid when you start to sleep
	// The innkeeper whose RentRoomScript rents out a_bed (an actor in the bed's cell).
	RE::Actor* InnkeeperOf(RE::TESObjectREFR* a_bed)
	{
		auto* cell = a_bed ? a_bed->GetParentCell() : nullptr;
		if (!cell) {
			return nullptr;
		}
		RE::Actor* found = nullptr;
		cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* a = r ? r->As<RE::Actor>() : nullptr;
			if (a && !a->IsPlayerRef() && InnkeeperBed(a) == a_bed) {
				found = a;
				return RE::BSContainer::ForEachResult::kStop;
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		return found;
	}

	// The vanilla terms the innkeepers' rent dialogue uses (RentRoomScript.RentRoom(DialogueGenericScript)):
	// DialogueGenericScript.RoomRentalCost (price), .Gold, .RentHours (24 in DialogueGenericScript.psc).
	struct RentTerms
	{
		std::int32_t        cost = 0;
		float               hours = 0.0f;
		RE::TESBoundObject* gold = nullptr;
	};

	bool GetRentTerms(RentTerms& a_out)
	{
		auto* quest = RE::TESForm::LookupByEditorID<RE::TESQuest>("DialogueGeneric");
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
		if (!quest || !policy) {
			logger::error("rent: quest DialogueGeneric {}", quest ? "found, but no Papyrus VM" : "not found");
			return false;
		}
		const auto handle = policy->GetHandleForObject(quest->GetFormType(), quest);
		RE::BSTSmartPointer<RE::BSScript::Object> obj;
		if (handle == policy->EmptyHandle() || !vm->FindBoundObject(handle, "DialogueGenericScript", obj) || !obj) {
			logger::error("rent: DialogueGenericScript not found on quest DialogueGeneric {:08X}", quest->GetFormID());
			return false;
		}
		auto objectProp = [&](const char* a_name, RE::FormType a_type) -> RE::TESForm* {
			const auto* v = obj->GetProperty(a_name);
			if (!v || !v->IsObject() || !v->GetObject()) {
				return nullptr;
			}
			return static_cast<RE::TESForm*>(v->GetObject()->Resolve(static_cast<RE::VMTypeID>(a_type)));
		};
		auto* cost = static_cast<RE::TESGlobal*>(objectProp("RoomRentalCost", RE::FormType::Global));
		auto* gold = static_cast<RE::TESBoundObject*>(objectProp("Gold", RE::FormType::Misc));
		const auto* hours = obj->GetProperty("RentHours");
		if (!cost || !gold || !hours || !hours->IsFloat()) {
			logger::error("rent: DialogueGenericScript properties missing (RoomRentalCost {}, Gold {}, RentHours {})", cost ? "ok" : "none",
				gold ? "ok" : "none", hours && hours->IsFloat() ? "ok" : "none");
			return false;
		}
		a_out.cost = static_cast<std::int32_t>(cost->value);
		a_out.hours = hours->GetFloat();
		a_out.gold = gold;
		return a_out.hours > 0.0f;
	}

	// RegisterForSingleUpdateGameTime on the innkeeper's RentRoomScript: its OnUpdateGameTime -> ClearRoom ends the rent,
	// as after renting through dialogue. A new registration replaces the old one.
	void StartRentTimer(RE::Actor* a_keeper, float a_hours)
	{
		auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
		auto* policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
		if (!policy) {
			return;
		}
		const auto handle = policy->GetHandleForObject(a_keeper->GetFormType(), a_keeper);
		if (handle == policy->EmptyHandle()) {
			return;
		}
		RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
		auto*      args = RE::MakeFunctionArguments(static_cast<float>(a_hours));
		const bool queued = vm->DispatchMethodCall(handle, "RentRoomScript", "RegisterForSingleUpdateGameTime", args, callback);
		logger::info("rent: {:08X} {} RentRoomScript.RegisterForSingleUpdateGameTime({}) {}", a_keeper->GetFormID(), a_keeper->GetName(), a_hours,
			queued ? "queued" : "FAILED");
	}

	void MakeBedYours(RE::TESObjectREFR* a_bed, RE::Actor* a_keeper, RE::PlayerCharacter* a_pc)
	{
		a_bed->SetOwner(a_pc->GetActorBase());                                                     // Bed.SetActorOwner(player)
		a_keeper->AsActorValueOwner()->SetBaseActorValue(RE::ActorValue::kVariable09, 1.0f);  // innkeeper dialogue: "rented"
	}

	// A rent the plugin did not see paid (innkeeper dialogue, CHIM, another mod): it was found within 2 s of renting while
	// you are in the inn, so it is taken to last RentHours from now.
	void NoteNewRent(RE::TESObjectREFR* a_bed, float a_now)
	{
		if (g_rent.bed == a_bed->GetFormID()) {
			return;  // our own (paid when a sleep started)
		}
		RentTerms t;
		g_rent = {};
		g_rent.bed = a_bed->GetFormID();
		if (GetRentTerms(t)) {
			g_rent.until = a_now + t.hours / 24.0f;
			logger::info("rent of bed {:08X}: taken to run {} h from now (until day {:.3f})", g_rent.bed, t.hours, g_rent.until);
		}
	}

	// The bed was given back to the innkeeper although the rent we took the gold for has not run out: the old rent's
	// timer (it was replaced only when Papyrus ran our new one) ended it. It stays yours.
	bool KeepPaidRent(RE::TESObjectREFR* a_bed, RE::PlayerCharacter* a_pc, float a_now)
	{
		if (!a_bed || !g_rent.paidByUs || g_rent.bed != a_bed->GetFormID() || a_now >= g_rent.until) {
			return false;
		}
		auto* keeper = InnkeeperOf(a_bed);
		if (!keeper || keeper->IsDead()) {
			return false;
		}
		MakeBedYours(a_bed, keeper, a_pc);
		logger::info("bed {:08X} was given back to {:08X} {} although the rent runs until day {:.3f} (now {:.3f}): it stays yours, no gold taken",
			a_bed->GetFormID(), keeper->GetFormID(), keeper->GetName(), g_rent.until, a_now);
		return true;
	}

	// You chose Sleep in the Sleep/Wait menu (TESSleepStartEvent: sent only when the sleep starts, not when the menu
	// is cancelled).
	void OnSleepStart(float a_start, float a_end)
	{
		if (!g_ready || !g_set.rentOnSleep) {
			return;
		}
		auto* pc = RE::PlayerCharacter::GetSingleton();
		auto* process = pc ? pc->GetActorRuntimeData().currentProcess : nullptr;
		auto  furn = process ? process->GetOccupiedFurniture().get() : RE::NiPointer<RE::TESObjectREFR>{};
		std::scoped_lock lk(g_lock);
		const float now = Now();
		logger::info("sleep starts: day {:.3f} to {:.3f} ({:.1f} h), now {:.3f}, in bed {:08X}", a_start, a_end, (a_end - a_start) * 24.0f, now,
			furn ? furn->GetFormID() : 0);
		if (!furn || !IsBed(furn.get())) {
			return;
		}
		auto* bed = furn.get();
		auto* keeper = InnkeeperOf(bed);
		if (!keeper) {
			logger::info("sleep: bed {:08X} is not rented out by an innkeeper here: nothing to pay", bed->GetFormID());
			return;
		}
		if (keeper->IsDead()) {
			logger::info("sleep: the innkeeper {:08X} {} is dead: nothing to pay", keeper->GetFormID(), keeper->GetName());
			return;
		}
		const bool yours = bed->GetOwner() == pc->GetActorBase();
		const bool known = g_rent.bed == bed->GetFormID() && g_rent.until > 0.0f;
		if (yours && known && a_end <= g_rent.until) {
			logger::info("sleep: bed {:08X} is rented until day {:.3f}, after you wake up: nothing to pay", bed->GetFormID(), g_rent.until);
			return;
		}
		if (yours && !known) {
			// Version 19: a rent whose end is not known (made before version 17, or one this plugin did not see start)
			// could run out during this sleep - in the 10:33 test it did, and the room was not yours on waking. You paid
			// for it already, so nothing is charged: the innkeeper's rent timer starts again for RentHours from now (a new
			// RegisterForSingleUpdateGameTime replaces the old one) and the rent is kept yours until then.
			RentTerms t;
			if (!GetRentTerms(t)) {
				return;
			}
			StartRentTimer(keeper, t.hours);
			g_rent.bed = bed->GetFormID();
			g_rent.until = a_start + t.hours / 24.0f;
			g_rent.paidByUs = true;  // kept yours by KeepPaidRent until 'until', like a rent paid at sleep start
			logger::info("sleep: bed {:08X} is rented, its end not known (a rent from before version 17): taken over, no gold taken; "
						 "the rent now runs {} h from the sleep start, until day {:.3f}",
				bed->GetFormID(), t.hours, g_rent.until);
			return;
		}
		RentTerms t;
		if (!GetRentTerms(t)) {
			return;
		}
		auto       counts = pc->GetInventoryCounts();
		const auto have = counts.contains(t.gold) ? counts[t.gold] : 0;
		if (have < t.cost) {
			logger::info("sleep: room price {} gold, you have {}: not rented", t.cost, have);
			Notify(std::format("Inn Room Privacy: you need {} gold to rent this bed.", t.cost).c_str());
			return;
		}
		pc->RemoveItem(t.gold, t.cost, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
		MakeBedYours(bed, keeper, pc);
		StartRentTimer(keeper, t.hours);
		// version 18: the room is yours from this moment, so the sleep steps that follow already keep it private
		if (g_st.bed != bed->GetFormID()) {
			if (g_st.bed) {
				EndRental("a room was rented somewhere else");
			}
			g_st.bed = bed->GetFormID();
			g_st.active = true;  // you are lying in its bed
			logger::info("rented bed {:08X} in {} as the sleep starts: its room is kept private from the first sleep step", g_st.bed,
				bed->GetParentCell() ? bed->GetParentCell()->GetFormEditorID() : "");
		}
		g_rent.bed = bed->GetFormID();
		g_rent.until = a_start + t.hours / 24.0f;
		g_rent.paidByUs = true;
		logger::info("sleep: {} - paid {} gold (had {}) to {:08X} {}; bed {:08X} is yours for {} h, until day {:.3f}",
			yours ? "the rent would run out during this sleep" : "the bed was not yours", t.cost, have, keeper->GetFormID(), keeper->GetName(),
			bed->GetFormID(), t.hours, g_rent.until);
		Notify(std::format("Inn Room Privacy: you paid {} gold for the room.", t.cost).c_str());
	}

	void Tick();

	void Tick()
	{
		if (!g_ready || !g_quest || !g_evicted) {
			return;
		}
		auto* pc = RE::PlayerCharacter::GetSingleton();
		if (!pc || !pc->Is3DLoaded()) {
			return;
		}
		if (g_restartQuest && g_quest->IsRunning()) {
			g_restartQuest = false;
			g_quest->Stop();
			logger::info("quest restarted once: this save is from before 1.0.8 and its quest lacked the new aliases");
			return;
		}
		if (!g_quest->IsRunning()) {
			if (!g_quest->IsStarting()) {
				g_quest->Start();
			}
			return;
		}

		std::scoped_lock lk(g_lock);
		const float now = Now();
		if (g_skipActive && !SkipGuardOn()) {
			EndSkip();  // version 18: the watched sleep/wait is over
		}

		// time is up for someone - never while the room is still yours: released NPCs walked (or were placed by the
		// next Sleep/Wait) straight back into the room. Everyone is released when the rent ends (EndRental).
		for (auto& s : g_st.slots) {
			if (s.actor && now >= s.until && !g_st.active) {
				Release(s);
			}
		}

		// is the rented bed still ours?
		RE::TESObjectREFR* bed = g_st.bed ? RE::TESForm::LookupByID<RE::TESObjectREFR>(g_st.bed) : nullptr;
		if (g_st.bed && !RentedByPlayer(bed, pc) && !KeepPaidRent(bed, pc, now)) {
			EndRental("rent time over");
			bed = nullptr;
		}

		auto* cell = pc->GetParentCell();
		if (!cell || !cell->IsInteriorCell()) {
			return;
		}

		// look for a bed rented in this inn (also when a different inn's room is still ours)
		if ((!bed || bed->GetParentCell() != cell) && std::chrono::steady_clock::now() >= g_nextScan) {
			g_nextScan = std::chrono::steady_clock::now() + 2s;
			if (auto* found = FindRentedBed(cell, pc); found && found != bed) {
				if (g_st.bed) {
					EndRental("a room was rented somewhere else");
				}
				bed = found;
				g_st.bed = found->GetFormID();
				g_st.active = false;
				logger::info("rented bed {:08X} in {}", g_st.bed, cell->GetFormEditorID());
				NoteNewRent(found, now);
			}
		}
		if (!bed || bed->GetParentCell() != cell) {
			return;
		}

		const auto bedPos = bed->GetPosition();
		if (g_room.bed != bed->GetFormID()) {
			MeasureRoom(bed);
			PickSeat(bed, cell);
		}
		const bool playerIn = InRoom(bedPos, pc->GetPosition());
		if (!g_st.active) {
			// (13) before you first walk in: a door someone else locked must still open for you
			if (g_set.lockDoor) {
				auto* d = g_st.door.door ? RE::TESForm::LookupByID<RE::TESObjectREFR>(g_st.door.door) : nullptr;
				if (!d) {
					g_st.door = {};
					d = RoomDoor(bed, cell);
					if (d) {
						g_st.door.door = d->GetFormID();
						logger::info("room door {:08X}", g_st.door.door);
					}
				}
				if (d) {
					TakeOverLockedDoor(d);
					if (g_st.door.lockedByUs && pc->GetPosition().GetDistance(d->GetPosition()) < g_set.unlockDistance) {
						UnlockDoor(d);
						logger::info("room door unlocked for you (before you first walked in)");
					}
				}
			}
			if (!playerIn) {
				return;
			}
			g_st.active = true;
			Notify("Inn Room Privacy: this room is yours - others are leaving.");
		}

		EnsureDest(bed, cell);

		// door first, so we know who is near it
		RE::TESObjectREFR* door = nullptr;
		if (g_set.lockDoor) {
			door = g_st.door.door ? RE::TESForm::LookupByID<RE::TESObjectREFR>(g_st.door.door) : nullptr;
			if (!door) {
				g_st.door = {};
				door = RoomDoor(bed, cell);
				if (door) {
					g_st.door.door = door->GetFormID();
					logger::info("room door {:08X}", g_st.door.door);
				}
			}
			if (door) {
				TakeOverLockedDoor(door);
			}
		}
		// The door opens only for: you, a follower outside who is coming in, or a stranger still inside who has to get out.
		// Followers inside stay inside (the locked door keeps them in) until you walk to the door yourself.
		const auto doorPos = door ? door->GetPosition() : RE::NiPoint3{};
		const bool playerNearDoor = door && pc->GetPosition().GetDistance(doorPos) < g_set.unlockDistance;
		bool       followerComingIn = false;
		bool       strangerIn = false;
		std::unordered_set<RE::FormID> followersAtDoor;

		std::vector<RE::Actor*> toEvict;
		std::vector<RE::Actor*> toStop;  // version 18: about to walk into the room
		std::vector<RE::Actor*> followers;
		cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* a = r ? r->As<RE::Actor>() : nullptr;
			if (!a || a == pc || a->IsDisabled() || a->IsDead() || !a->Is3DLoaded()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto pos = a->GetPosition();
			const bool in = InRoom(bedPos, pos);
			if (ShowingYouTheRoom(a)) {
				for (auto& sl : g_st.slots) {
					if (sl.actor == a->GetFormID()) {
						Release(sl);  // sent away before her walk to your room: her keep-away package ends
					}
				}
				if (door && !in && pos.GetDistance(doorPos) < g_set.unlockDistance * 2.0f) {
					followerComingIn = true;  // the door opens for her
				}
				Why(a, "the innkeeper showing you your room - left alone");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (IsFollower(a, pc)) {
				for (auto& sl : g_st.slots) {
					if (sl.actor == a->GetFormID()) {
						logger::info("{:08X} {} is your follower now: no longer kept out of the room", a->GetFormID(), a->GetName());
						Release(sl);  // sent out before she became a follower (or before this version knew her as one)
					}
				}
				followers.push_back(a);
				if (in) {
					Why(a, "follower - stays");
				} else if (door && (DrivenByOtherMod(a) || (g_guestFaction && a->GetFactionRank(g_guestFaction, false) >= 0) || MovementBlocked(a)) &&
						   pos.GetDistance(doorPos) < g_set.unlockDistance * 2.0f) {
					// also a follower we keep in the room who is still outside, or one the locked door blocks:
					// the door opens for her while she is there
					// a follower outside on her way to bed (Sleep In Bed's package): the door opens for her as long as
					// she is there, from twice as far, with no time limit
					// At most 20 s per approach: a follower stuck near the door (Herika, walking to the player's bed) kept
					// it unlocked for minutes, and strangers walked in through it and left it open.
					auto [it, fresh] = g_atDoorSince.try_emplace(a->GetFormID(), std::chrono::steady_clock::now());
					if (std::chrono::steady_clock::now() - it->second < 20s) {
						followerComingIn = true;
					} else if (g_loggedStuckAtDoor.insert(a->GetFormID()).second) {
						logger::info("follower {:08X} {} has been near the door for 20 s without coming in: door locked again",
							a->GetFormID(), a->GetName());
					}
					followersAtDoor.insert(a->GetFormID());
				} else if (door && pos.GetDistance(doorPos) < g_set.unlockDistance) {
					// the door opens for a follower outside for 8 seconds; one who just stands there after that is not
					// let in again until they walk away from the door and come back
					auto [it, fresh] = g_atDoorSince.try_emplace(a->GetFormID(), std::chrono::steady_clock::now());
					if (std::chrono::steady_clock::now() - it->second < 8s) {
						followerComingIn = true;
					}
					followersAtDoor.insert(a->GetFormID());
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (!in) {
				// Version 18: someone walking towards the room (through the door or an open side) who would be inside
				// it within a second is sent away at the edge, before stepping in.
				const auto id = a->GetFormID();
				const auto steadyNow = std::chrono::steady_clock::now();
				if (InRoom(bedPos, pos, g_set.approachMargin)) {
					if (auto it = g_lastSeen.find(id); it != g_lastSeen.end()) {
						const float dt = std::chrono::duration<float>(steadyNow - it->second.when).count();
						const auto  step = pos - it->second.pos;
						if (dt > 0.1f && dt < 1.5f && step.Length() > 10.0f) {
							const auto ahead = pos + step * (1.0f / dt);  // where she is in one second at this pace
							if (InRoom(bedPos, ahead) && !AllowedInRoom(a, pc, bed)) {
								toStop.push_back(a);
							}
						}
					}
					g_lastSeen[id] = { pos, steadyNow };
				} else {
					g_lastSeen.erase(id);
				}
				return RE::BSContainer::ForEachResult::kContinue;
			}
			g_lastSeen.erase(a->GetFormID());
			// sitting or lying on something outside the room (the bed next door): not in our room
			if (auto furn = a->GetOccupiedFurniture().get(); furn && IsBed(furn.get()) && furn.get() != bed &&
																 !InRoom(bedPos, furn->GetPosition())) {
				Why(a, "lying in another bed outside the room");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			// Version 18: an NPC in a quest scene is left alone (logged once)
			if (auto* scene = a->GetCurrentScene(); scene && scene->parentQuest && scene->parentQuest->GetType() != RE::QUEST_DATA::Type::kNone) {
				AllowedInRoom(a, pc, bed);  // logs the quest and scene once
				Why(a, "in a quest scene - left alone");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (InOStimScene(a)) {
				if (InOStimScene(pc) && g_partners.insert(a->GetFormID()).second) {
					logger::info("{:08X} {} is in a sex scene (OStim or SexLab) with you: may stay in your room for the rest of this game session",
						a->GetFormID(), a->GetName());
				}
				Why(a, "in an OStim or SexLab scene - left alone");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (g_partners.contains(a->GetFormID())) {
				for (auto& sl : g_st.slots) {
					if (sl.actor == a->GetFormID()) {
						Release(sl);  // sent out before the scene: the keep-away package ends
					}
				}
				Why(a, "your OStim or SexLab partner this game session - stays");
				return RE::BSContainer::ForEachResult::kContinue;
			}
			if (!g_st.door.lockedByUs) {
				strangerIn = true;  // walking out: the door opens for them
			}
			if (a->IsInCombat()) {
				strangerIn = true;
				Why(a, "in combat - left alone");
			} else {
				toEvict.push_back(a);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::erase_if(g_atDoorSince, [&](const auto& e) { return !followersAtDoor.contains(e.first); });
		std::erase_if(g_loggedStuckAtDoor, [&](RE::FormID f) { return !followersAtDoor.contains(f); });
		for (auto it = g_inSince.begin(); it != g_inSince.end();) {
			const bool still = std::ranges::any_of(toEvict, [&](RE::Actor* a) { return a->GetFormID() == it->first; });
			it = still ? std::next(it) : g_inSince.erase(it);
		}
		const bool doorWasLocked = g_st.door.lockedByUs;
		if (doorWasLocked && door) {
			for (auto* a : toEvict) {
				if (!std::ranges::any_of(g_st.slots, [&](const Slot& sl) { return sl.actor == a->GetFormID(); })) {
					LogAtDoor(door, std::format("{:08X} {} found inside the locked room", a->GetFormID(), a->GetName()).c_str());
				}
			}
		}
		// Version 18: the v17 pass that moved strangers out after waking is gone: the sleep/wait steps themselves are
		// watched (GuardRoom). Someone still found inside in the 1.5 s guard right after the menu closed did not walk in
		// past you and goes straight to the waiting spot (should not happen; logged by Evict).
		const bool timeJump = SkipGuardOn();
		for (auto* a : toEvict) {
			Evict(a, now, doorWasLocked || timeJump);
		}
		for (auto* a : toStop) {
			if (auto key = std::format("{:08X}|heading in", a->GetFormID()); g_said.insert(key).second) {
				logger::info("{:08X} {} was walking into your room (package {}): sent away at the edge", a->GetFormID(), a->GetName(), PackageText(a));
			}
			KeepAway(a, now, "was walking into the room");
		}

		// Nether's Follower Framework "Follower Tavern" sends followers to the serving wench for a drink (package
		// nwsFollowerTavernTravel). In your rented room that pulled Herika out of bed and to the locked door. While you
		// are in your room it is stopped; NFF starts it again in the next inn.
		// (IsEnabled, not IsRunning: CommonLib's IsRunning is also true for a quest that is stopped)
		if (g_nffTavern && playerIn && g_nffTavern->IsEnabled()) {
			g_nffTavern->Stop();
			logger::info("Nether's Follower Framework tavern quest stopped: it sends followers out of your room to the serving wench");
		}

		// Vanilla "lucky to find that" (WIAddItem01, Skyrim.esm 0x2C437): when you pick something up, the game picks an NPC
		// nearby and sends her to you to say it (package WIAddItem01SayToPackage on alias 2 "Spectator"). In your rented
		// room that walked a stranger in through the door, only to be sent out again. While you are in your room the
		// quest is stopped when its spectator is not one of your followers (or your OStim/SexLab partner).
		if (playerIn) {
			static auto* wiAddItem01 = RE::TESForm::LookupByID<RE::TESQuest>(0x2C437);
			if (wiAddItem01 && wiAddItem01->IsEnabled()) {
				for (const auto& [aliasID, handle] : wiAddItem01->refAliasMap) {
					if (aliasID != 2) {
						continue;
					}
					auto  ref = handle.get();
					auto* a = ref ? ref->As<RE::Actor>() : nullptr;
					if (a && !IsFollower(a, pc) && !g_partners.contains(a->GetFormID())) {
						logger::info("{:08X} {} was sent to you to say \"lucky to find that\" (WIAddItem01): stopped, you are in your rented room",
							a->GetFormID(), a->GetName());
						wiAddItem01->Stop();
						a->EvaluatePackage(true, false);
					}
					break;
				}
			}
		}

		// Followers are kept in the room only while you are calm: with your weapon out or in combat they are released at
		// once, so their own follower AI takes over again (they draw their weapons with you and fight).
		const bool playerReady = pc->AsActorState()->IsWeaponDrawn() || pc->IsInCombat();
		UpdateGuests(followers, playerIn && !playerNearDoor && !playerReady);

		if (door) {
			const bool letThrough = playerNearDoor || followerComingIn || strangerIn;
			if (g_st.door.lockedByUs) {
				if (letThrough) {
					UnlockDoor(door);
					logger::info("room door unlocked for {}", playerNearDoor ? "you" : followerComingIn ? "a follower coming in" : "a stranger leaving");
				} else if (const auto state = RE::BGSOpenCloseForm::GetOpenState(door);
						   (state == RE::BGSOpenCloseForm::OPEN_STATE::kOpen || state == RE::BGSOpenCloseForm::OPEN_STATE::kOpening) &&
						   std::chrono::steady_clock::now() - g_lastDoorClose > 3s) {
					// Locked, but open: an NPC whose schedule takes them into the room opened it anyway (the game lets
					// some NPCs through locked doors, for example the inn's own people), and was then sent out or moved
					// to the waiting spot. Nobody shut it behind them, so it is closed again here.
					// Only a door that is open or opening: while it is closing (its close animation) it is left alone,
					// or each check would start the close animation over again (version 2 did, non-stop).
					g_lastDoorClose = std::chrono::steady_clock::now();
					LogAtDoor(door, "room door open while locked");
					RE::BGSOpenCloseForm::SetOpenState(door, false, false);
					logger::info("room door found {} while locked (someone came through it): closed again",
						state == RE::BGSOpenCloseForm::OPEN_STATE::kOpen ? "open" : "opening");
				}
			} else if (playerIn && !letThrough) {
				LockDoor(door);
			}
		}
	}

	// ---------------------------------------------------------------- version 17: events
	class SleepStartSink final : public RE::BSTEventSink<RE::TESSleepStartEvent>
	{
	public:
		static SleepStartSink* Get()
		{
			static SleepStartSink sink;
			return &sink;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::TESSleepStartEvent* a_event, RE::BSTEventSource<RE::TESSleepStartEvent>*) override
		{
			if (a_event) {
				OnSleepStart(a_event->sleepStartTime, a_event->desiredSleepEndTime);
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	class MenuSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		static MenuSink* Get()
		{
			static MenuSink sink;
			return &sink;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			if (a_event && !a_event->opening && a_event->menuName == RE::SleepWaitMenu::MENU_NAME) {
				bool watched = false;
				std::uint32_t steps = 0;
				{
					std::scoped_lock lk(g_lock);
					watched = g_skipActive;
					steps = g_skipSteps;
					if (watched) {
						g_skipGuardUntil = (std::chrono::steady_clock::now() + 1500ms).time_since_epoch().count();
					}
				}
				if (watched) {
					logger::info("Sleep/Wait Menu closed after {} watched steps: the room is checked every frame for 1.5 s more", steps);
				}
				if (g_ready) {
					SKSE::GetTaskInterface()->AddTask([] { GuardRoom("Sleep/Wait Menu closed, frame"); });
				}
			}
			return RE::BSEventNotifyControl::kContinue;
		}
	};

	// ---------------------------------------------------------------- the co-save
	constexpr std::uint32_t kRecord = 'ROOM';
	constexpr std::uint32_t kQuestRecord = 'QVER';
	constexpr std::uint32_t kRentRecord = 'RENT';  // version 17
	constexpr std::uint32_t kQuestLayout = 2;  // 2 = quest with Seat and Guest aliases (1.0.8)
	constexpr std::uint32_t kRecordVersion = 2;  // 2 = the door's own owner (version 4)

	void OnSave(SKSE::SerializationInterface* a_intfc)
	{
		std::scoped_lock lk(g_lock);
		if (!a_intfc->OpenRecord(kRecord, kRecordVersion)) {
			return;
		}
		a_intfc->WriteRecordData(g_st.bed);
		a_intfc->WriteRecordData(g_st.active);
		for (const auto& s : g_st.slots) {
			a_intfc->WriteRecordData(s.actor);
			a_intfc->WriteRecordData(s.until);
		}
		const auto& d = g_st.door;
		a_intfc->WriteRecordData(d.door);
		a_intfc->WriteRecordData(d.saved);
		a_intfc->WriteRecordData(d.hadLock);
		a_intfc->WriteRecordData(d.level);
		a_intfc->WriteRecordData(d.locked);
		a_intfc->WriteRecordData(d.key);
		a_intfc->WriteRecordData(d.lockedByUs);
		a_intfc->WriteRecordData(d.ownerSaved);
		a_intfc->WriteRecordData(d.owner);
		if (a_intfc->OpenRecord(kQuestRecord, 1)) {
			a_intfc->WriteRecordData(kQuestLayout);
		}
		if (a_intfc->OpenRecord(kRentRecord, 1)) {
			a_intfc->WriteRecordData(g_rent.bed);
			a_intfc->WriteRecordData(g_rent.until);
			a_intfc->WriteRecordData(g_rent.paidByUs);
		}
	}

	RE::FormID Resolve(SKSE::SerializationInterface* a_intfc, RE::FormID a_id)
	{
		RE::FormID out = 0;
		return a_id && a_intfc->ResolveFormID(a_id, out) ? out : 0;
	}

	void OnLoad(SKSE::SerializationInterface* a_intfc)
	{
		std::scoped_lock lk(g_lock);
		g_st = {};
		g_lastEval.clear();
		g_inSince.clear();
		g_atDoorSince.clear();
		g_room = {};
		g_said.clear();
		std::uint32_t type, version, length;
		g_restartQuest = true;
		g_rent = {};
		g_skipGuardUntil = 0;
		g_skipActive = false;
		g_skipPrev.clear();
		g_skipKept.clear();
		g_lastSeen.clear();
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
			if (type == kRentRecord && version == 1) {
				a_intfc->ReadRecordData(g_rent.bed);
				a_intfc->ReadRecordData(g_rent.until);
				a_intfc->ReadRecordData(g_rent.paidByUs);
				g_rent.bed = Resolve(a_intfc, g_rent.bed);
				continue;
			}
			if (type == kQuestRecord) {
				std::uint32_t layout = 0;
				a_intfc->ReadRecordData(layout);
				g_restartQuest = layout < kQuestLayout;
				continue;
			}
			if (type != kRecord || version < 1 || version > kRecordVersion) {
				continue;
			}
			a_intfc->ReadRecordData(g_st.bed);
			a_intfc->ReadRecordData(g_st.active);
			g_st.bed = Resolve(a_intfc, g_st.bed);
			for (auto& s : g_st.slots) {
				a_intfc->ReadRecordData(s.actor);
				a_intfc->ReadRecordData(s.until);
				s.actor = Resolve(a_intfc, s.actor);
			}
			auto& d = g_st.door;
			a_intfc->ReadRecordData(d.door);
			a_intfc->ReadRecordData(d.saved);
			a_intfc->ReadRecordData(d.hadLock);
			a_intfc->ReadRecordData(d.level);
			a_intfc->ReadRecordData(d.locked);
			a_intfc->ReadRecordData(d.key);
			a_intfc->ReadRecordData(d.lockedByUs);
			if (version >= 2) {
				a_intfc->ReadRecordData(d.ownerSaved);
				a_intfc->ReadRecordData(d.owner);
				d.owner = Resolve(a_intfc, d.owner);
			}
			d.door = Resolve(a_intfc, d.door);
			d.key = Resolve(a_intfc, d.key);
		}
		logger::info("loaded: bed {:08X}, active {}; rent of bed {:08X} until day {:.3f} (0 = not known), paid by us {}", g_st.bed, g_st.active,
			g_rent.bed, g_rent.until, g_rent.paidByUs);
	}

	void OnRevert(SKSE::SerializationInterface*)
	{
		std::scoped_lock lk(g_lock);
		g_st = {};
		g_rent = {};
		g_skipGuardUntil = 0;
		g_skipActive = false;
		g_skipPrev.clear();
		g_skipKept.clear();
		g_lastSeen.clear();
		g_lastEval.clear();
		g_inSince.clear();
		g_atDoorSince.clear();
		g_room = {};
		g_said.clear();
	}

	// ---------------------------------------------------------------- start-up
	void StartTicker()
	{
		std::thread([] {
			for (;;) {
				// version 18: right after a watched sleep/wait the room is checked every frame (about every 15 ms)
				if (SkipGuardOn()) {
					std::this_thread::sleep_for(15ms);
					if (g_ready) {
						SKSE::GetTaskInterface()->AddTask([] { GuardRoom("after the time skip, frame"); });
					}
					continue;
				}
				std::this_thread::sleep_for(500ms);
				if (g_ready) {
					SKSE::GetTaskInterface()->AddTask([] { Tick(); });
				}
			}
		}).detach();
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kDataLoaded:
			{
				auto* dh = RE::TESDataHandler::GetSingleton();
				g_evicted = dh ? dh->LookupForm<RE::TESFaction>(0x800, kPlugin) : nullptr;
				g_quest = dh ? dh->LookupForm<RE::TESQuest>(0x801, kPlugin) : nullptr;
				g_followerFaction = RE::TESForm::LookupByID<RE::TESFaction>(kCurrentFollowerFaction);
				g_nffTavern = dh ? dh->LookupForm<RE::TESQuest>(0x0FAC6E, "nwsFollowerFramework.esp") : nullptr;
				logger::info("Nether's Follower Framework tavern quest: {}", g_nffTavern ? "found" : "not installed");
				g_guestFaction = dh ? dh->LookupForm<RE::TESFaction>(0x803, kPlugin) : nullptr;
				if (!g_evicted || !g_quest || !g_guestFaction) {
					logger::error("{} is not active or is an old version - Inn Room Privacy does nothing", kPlugin);
					RE::DebugMessageBox("Inn Room Privacy: InnRoomPrivacy.esp is missing, not enabled, or an old version.");
					return;
				}
				logger::info("ready: faction {:08X}, quest {:08X}", g_evicted->GetFormID(), g_quest->GetFormID());
				if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
					events->GetEventSource<RE::TESSleepStartEvent>()->AddEventSink(SleepStartSink::Get());
				}
				if (auto* ui = RE::UI::GetSingleton()) {
					ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::Get());
				}
				logger::info("watching: sleep start (rent paid then), Sleep/Wait Menu closing");
				StartTicker();
			}
			break;
		case SKSE::MessagingInterface::kPreLoadGame:
			g_ready = false;
			break;
		case SKSE::MessagingInterface::kPostLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			g_ready = true;
			break;
		default:
			break;
		}
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	// version 15: keep the last 5 logs (InnRoomPrivacy.log is this session, InnRoomPrivacy.1.log the one before, up to .4.log)
	SKSE::Init(a_skse, { .logRotate = 4 });
	logger::info("InnRoomPrivacy 19 loading; game runtime {}", REL::Module::get().version().string());
	LoadSettings();
	SKSE::AllocTrampoline(64);
	InstallSleepStepHook();
	auto* ser = SKSE::GetSerializationInterface();
	ser->SetUniqueID('IRPV');
	ser->SetSaveCallback(OnSave);
	ser->SetLoadCallback(OnLoad);
	ser->SetRevertCallback(OnRevert);
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
