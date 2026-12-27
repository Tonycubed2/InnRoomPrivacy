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
#include "PCH.h"

#include <SimpleIni.h>
#include <deque>
#include <sstream>

#undef GetObject  // windows.h maps it to GetObjectW

SKSEPluginInfo(
	.Version = REL::Version{ 15, 0, 0, 0 },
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
		logger::info("settings: radius {}-{}, floor +{}/-{}, keep away {} h, lock door {}, unlock distance {}", g_set.minRadius, g_set.roomRadius,
			g_set.floorAbove, g_set.floorBelow, g_set.keepAwayHours, g_set.lockDoor, g_set.unlockDistance);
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

	std::mutex       g_lock;
	State            g_st;
	std::atomic_bool g_ready = false;
	bool             g_restartQuest = false;  // a save from before 1.0.8: the quest has no Seat/Guest aliases until it restarts

	RE::TESQuest*   g_quest = nullptr;
	RE::TESFaction* g_evicted = nullptr;
	RE::TESFaction* g_followerFaction = nullptr;
	RE::TESQuest*   g_nffTavern = nullptr;  // Nether's Follower Framework "Follower Tavern" (nwsFollowerTavern)
	RE::TESFaction* g_guestFaction = nullptr;

	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_lastEval;
	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_inSince;  // sent out but still in the room since
	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_atDoorSince;  // follower waiting outside the door since
	std::chrono::steady_clock::time_point g_lastDoorClose{};  // last time a locked door found open was closed again
	std::chrono::steady_clock::time_point                                 g_nextScan{};
	std::unordered_set<std::string>                                       g_said;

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

	void Evict(RE::Actor* a, float a_now, bool a_moveNow)
	{
		const auto id = a->GetFormID();
		const auto steady = std::chrono::steady_clock::now();
		for (auto& s : g_st.slots) {
			if (s.actor == id) {
				s.until = a_now + g_set.keepAwayHours / 24.0f;  // came back in: the time starts again
				auto [it, fresh] = g_inSince.try_emplace(id, steady);
				if (a_moveNow || (!fresh && steady - it->second > 10s)) {
					// sent out, but still in the room 10 seconds later: log what holds them, then move them to the waiting spot
					auto furn = a->GetOccupiedFurniture().get();
					logger::info("{:08X} {} {}: package {}, in evicted faction {}, furniture {:08X}, "
								 "in combat {}, AI processing {}",
						id, a->GetName(), a_moveNow ? "back inside the locked room (placed there while time passed)" : "still in the room 10 s after being sent out", PackageText(a), a->GetFactionRank(g_evicted, false) >= 0, furn ? furn->GetFormID() : 0,
						a->IsInCombat(), a->GetActorRuntimeData().currentProcess ? "yes" : "no");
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
						logger::info("moved {:08X} {} to the waiting spot {:08X}", id, a->GetName(), dest->GetFormID());
					}
					it->second = steady;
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
			g_inSince[id] = steady;
			logger::info("sent out {:08X} {} (slot {}); package now {}", id, a->GetName(), i + 1, PackageText(a));
			if (a_moveNow) {
				// The door was locked, so they did not walk in: the game put them here while time passed (Sleep/Wait),
				// following their own schedule. They go straight to the waiting spot instead of walking out past you.
				if (auto dest = g_quest->GetAliasedRef(0).get()) {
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
	bool GoodWaitingSpot(RE::TESObjectREFR* a_bed, RE::TESObjectREFR* a_spot)
	{
		const auto  bp = a_bed->GetPosition();
		const auto  p = a_spot->GetPosition();
		const float dz = p.z - bp.z;
		if (dz <= -g_set.floorBelow || dz >= g_set.floorAbove) {
			return true;
		}
		return !InRoom(bp, p, g_set.seatMargin);  // not in the room, and not within fSeatMargin of it
	}

	void EnsureDest(RE::TESObjectREFR* a_bed, RE::TESObjectCELL* a_cell)
	{
		const auto bedPos = a_bed->GetPosition();
		if (auto cur = g_quest->GetAliasedRef(0).get();
			cur && cur->GetParentCell() == a_cell && !cur->IsDisabled() && GoodWaitingSpot(a_bed, cur.get())) {
			return;
		}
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
			if (!GoodWaitingSpot(a_bed, r)) {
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
		auto* pick = seat ? seat : anyFurn ? anyFurn : exitDoor;
		if (pick) {
			g_quest->ForceRefIntoAlias(0, pick);
			logger::info("waiting spot: {:08X} {} ({:.0f} units from the bed, outside the room)", pick->GetFormID(),
				pick->GetBaseObject()->GetName(), pick->GetPosition().GetDistance(bedPos));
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

	// ---------------------------------------------------------------- every half second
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

		// time is up for someone - never while the room is still yours: released NPCs walked (or were placed by the
		// next Sleep/Wait) straight back into the room. Everyone is released when the rent ends (EndRental).
		for (auto& s : g_st.slots) {
			if (s.actor && now >= s.until && !g_st.active) {
				Release(s);
			}
		}

		// is the rented bed still ours?
		RE::TESObjectREFR* bed = g_st.bed ? RE::TESForm::LookupByID<RE::TESObjectREFR>(g_st.bed) : nullptr;
		if (g_st.bed && !RentedByPlayer(bed, pc)) {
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
					followerComingIn = true;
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
				return RE::BSContainer::ForEachResult::kContinue;
			}
			// sitting or lying on something outside the room (the bed next door): not in our room
			if (auto furn = a->GetOccupiedFurniture().get(); furn && IsBed(furn.get()) && furn.get() != bed &&
																 !InRoom(bedPos, furn->GetPosition())) {
				Why(a, "lying in another bed outside the room");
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
		for (auto* a : toEvict) {
			Evict(a, now, doorWasLocked);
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

	// ---------------------------------------------------------------- the co-save
	constexpr std::uint32_t kRecord = 'ROOM';
	constexpr std::uint32_t kQuestRecord = 'QVER';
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
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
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
		logger::info("loaded: bed {:08X}, active {}", g_st.bed, g_st.active);
	}

	void OnRevert(SKSE::SerializationInterface*)
	{
		std::scoped_lock lk(g_lock);
		g_st = {};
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
	logger::info("InnRoomPrivacy 15 loading; game runtime {}", REL::Module::get().version().string());
	LoadSettings();
	auto* ser = SKSE::GetSerializationInterface();
	ser->SetUniqueID('IRPV');
	ser->SetSaveCallback(OnSave);
	ser->SetLoadCallback(OnLoad);
	ser->SetRevertCallback(OnRevert);
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
