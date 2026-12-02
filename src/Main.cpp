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

#undef GetObject  // windows.h maps it to GetObjectW

SKSEPluginInfo(
	.Version = REL::Version{ 1, 0, 2, 0 },
	.Name = "InnRoomPrivacy"sv,
	.Author = "tonycubed2"sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

namespace
{
	constexpr auto          kPlugin = "InnRoomPrivacy.esp"sv;
	constexpr std::uint32_t kSlots = 24;              // aliases 1..24 in IRP_EvictQuest; alias 0 = "Dest"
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

	RE::TESQuest*   g_quest = nullptr;
	RE::TESFaction* g_evicted = nullptr;
	RE::TESFaction* g_followerFaction = nullptr;

	std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> g_lastEval;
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

	// ---------------------------------------------------------------- the room's shape
	// Rays go out flat from above the bed in kDirs directions; each stops at the first wall (line-of-sight collision).
	// Four heights (knee to head), the longest one counts, so a table, a low ceiling beam, a wardrobe or a person standing
	// in the room doesn't cut the room short.
	// The room's own size is the 75th percentile of those distances (so one doorway or open side doesn't make the whole
	// room huge), at least fMinRoomRadius and at most fMaxRoomRadius; in each direction the room ends at the wall or at
	// that size, whichever is nearer.
	constexpr int kDirs = 36;
	struct RoomShape
	{
		RE::FormID   bed = 0;
		RE::NiPoint3 center;
		float        reach[kDirs]{};
		float        size = 0.0f;
	} g_room;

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

	void MeasureRoom(RE::TESObjectREFR* a_bed)
	{
		auto*      cell = a_bed->GetParentCell();
		auto*      world = cell ? cell->GetbhkWorld() : nullptr;
		const auto bp = a_bed->GetPosition();
		g_room = {};
		g_room.bed = a_bed->GetFormID();
		g_room.center = bp;
		const float maxR = g_set.roomRadius + 300.0f;
		std::vector<float> all;
		for (int i = 0; i < kDirs; ++i) {
			const float ang = static_cast<float>(i) * 6.2831853f / kDirs;
			float       best = 0.0f;
			for (float h : { 60.0f, 100.0f, 150.0f, 200.0f }) {
				const RE::NiPoint3 from{ bp.x, bp.y, bp.z + h };
				const RE::NiPoint3 to{ bp.x + std::cos(ang) * maxR, bp.y + std::sin(ang) * maxR, bp.z + h };
				best = std::max(best, RayFree(world, from, to));
			}
			g_room.reach[i] = best;
			all.push_back(best);
		}
		std::sort(all.begin(), all.end());
		g_room.size = std::clamp(all[(all.size() * 3) / 4], g_set.minRadius, g_set.roomRadius);
		for (auto& r : g_room.reach) {
			r = std::min(r, g_room.size);
		}
		std::string dirs;
		for (int i = 0; i < kDirs; i += 3) {
			dirs += std::format("{:.0f} ", g_room.reach[i]);
		}
		logger::info("room around bed {:08X}: size {:.0f}, walls every 30 deg: {}{}", g_room.bed, g_room.size, dirs,
			world ? "" : "(no physics world: plain circle)");
	}

	// true when a wall (line-of-sight collision) stands between the bed and a_pos at every height
	bool WallBetween(RE::TESObjectREFR* a_bed, const RE::NiPoint3& a_pos)
	{
		auto*      cell = a_bed->GetParentCell();
		auto*      world = cell ? cell->GetbhkWorld() : nullptr;
		const auto bp = a_bed->GetPosition();
		if (!world) {
			return false;
		}
		for (float h : { 60.0f, 100.0f, 150.0f, 200.0f }) {
			const RE::NiPoint3 from{ bp.x, bp.y, bp.z + h };
			const RE::NiPoint3 to{ a_pos.x, a_pos.y, bp.z + h };
			if (RayFree(world, from, to) >= FlatDist(bp, a_pos) - 60.0f) {
				return false;
			}
		}
		return true;
	}

	float RoomReachToward(const RE::NiPoint3& a_bed, const RE::NiPoint3& a_pos)
	{
		float ang = std::atan2(a_pos.y - a_bed.y, a_pos.x - a_bed.x);
		if (ang < 0.0f) {
			ang += 6.2831853f;
		}
		const float f = ang / 6.2831853f * kDirs;
		const int   i0 = static_cast<int>(f) % kDirs;
		const int   i1 = (i0 + 1) % kDirs;
		return std::max(g_room.reach[i0], g_room.reach[i1]);  // the wider of the two neighbours: no gaps between rays
	}

	// a_extra: added to the room edge (used to keep the waiting spot clear of the room)
	bool InRoom(const RE::NiPoint3& a_bed, const RE::NiPoint3& a_pos, float a_extra = 0.0f)
	{
		const float dz = a_pos.z - a_bed.z;
		if (dz <= -g_set.floorBelow || dz >= g_set.floorAbove) {
			return false;
		}
		return FlatDist(a_bed, a_pos) < RoomReachToward(a_bed, a_pos) + a_extra;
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

	bool RentedByPlayer(RE::TESObjectREFR* a_bed, RE::PlayerCharacter* a_pc)
	{
		return a_bed && a_bed->GetOwner() == a_pc->GetActorBase();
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
	bool IsFollower(RE::Actor* a, RE::PlayerCharacter* pc)
	{
		if (a->IsPlayerTeammate()) {
			return true;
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

	void Evict(RE::Actor* a, float a_now)
	{
		const auto id = a->GetFormID();
		const auto steady = std::chrono::steady_clock::now();
		for (auto& s : g_st.slots) {
			if (s.actor == id) {
				s.until = a_now + g_set.keepAwayHours / 24.0f;  // came back in: the time starts again
				if (auto it = g_lastEval.find(id); it == g_lastEval.end() || steady - it->second > 3s) {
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
			logger::info("sent out {:08X} {} (slot {})", id, a->GetName(), i + 1);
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
		const float d = FlatDist(bp, p);
		if (d > g_set.roomRadius + g_set.seatMargin) {
			return true;
		}
		return d > g_room.size + g_set.seatMargin && WallBetween(a_bed, p);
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
			logger::info("waiting spot: {:08X} {} ({:.0f} units from the bed)", pick->GetFormID(), pick->GetBaseObject()->GetName(),
				pick->GetPosition().GetDistance(bedPos));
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

	// An inner door (no load door) on the bed's floor, near the bed, and closer to this bed than to any other bed.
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
				if (std::abs(p.z - bedPos.z) < 150.0f && FlatDist(p, bedPos) < g_room.size + 200.0f) {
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
			Notify("Inn Room Privacy: the room door is locked behind them.");
		}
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

	void EndRental(const char* a_why)
	{
		for (auto& s : g_st.slots) {
			if (s.actor) {
				Release(s);
			}
		}
		RestoreDoor();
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
		if (!g_quest->IsRunning()) {
			if (!g_quest->IsStarting()) {
				g_quest->Start();
			}
			return;
		}

		std::scoped_lock lk(g_lock);
		const float now = Now();

		// time is up for someone
		for (auto& s : g_st.slots) {
			if (s.actor && now >= s.until) {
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
		}
		const bool playerIn = InRoom(bedPos, pc->GetPosition());
		if (!g_st.active) {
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
				door = FindRoomDoor(bed, cell);
				if (door) {
					g_st.door.door = door->GetFormID();
					logger::info("room door {:08X}", g_st.door.door);
				}
			}
		}
		const auto doorPos = door ? door->GetPosition() : RE::NiPoint3{};
		bool       someoneNearDoor = door && pc->GetPosition().GetDistance(doorPos) < g_set.unlockDistance;
		bool       strangerIn = false, followerOut = false;

		std::vector<RE::Actor*> toEvict;
		cell->ForEachReference([&](RE::TESObjectREFR* r) {
			auto* a = r ? r->As<RE::Actor>() : nullptr;
			if (!a || a == pc || a->IsDisabled() || a->IsDead() || !a->Is3DLoaded()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto pos = a->GetPosition();
			const bool in = InRoom(bedPos, pos);
			if (IsFollower(a, pc)) {
				if (in) {
					Why(a, "follower - stays");
				}
				if (!in) {
					followerOut = true;
				}
				if (door && pos.GetDistance(doorPos) < g_set.unlockDistance) {
					someoneNearDoor = true;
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
			strangerIn = true;
			if (a->IsInCombat()) {
				Why(a, "in combat - left alone");
			} else {
				toEvict.push_back(a);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		for (auto* a : toEvict) {
			Evict(a, now);
		}

		if (door) {
			if (g_st.door.lockedByUs) {
				if (someoneNearDoor) {
					UnlockDoor(door);
				}
			} else if (playerIn && !someoneNearDoor && !strangerIn && !followerOut) {
				LockDoor(door);
			}
		}
	}

	// ---------------------------------------------------------------- the co-save
	constexpr std::uint32_t kRecord = 'ROOM';
	constexpr std::uint32_t kRecordVersion = 1;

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
		g_room = {};
		g_said.clear();
		std::uint32_t type, version, length;
		while (a_intfc->GetNextRecordInfo(type, version, length)) {
			if (type != kRecord || version != kRecordVersion) {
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
				if (!g_evicted || !g_quest) {
					logger::error("{} is not active - Inn Room Privacy does nothing", kPlugin);
					RE::DebugMessageBox("Inn Room Privacy: InnRoomPrivacy.esp is missing or not enabled.");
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
	SKSE::Init(a_skse);
	logger::info("InnRoomPrivacy 1.0.2 loading; game runtime {}", REL::Module::get().version().string());
	LoadSettings();
	auto* ser = SKSE::GetSerializationInterface();
	ser->SetUniqueID('IRPV');
	ser->SetSaveCallback(OnSave);
	ser->SetLoadCallback(OnLoad);
	ser->SetRevertCallback(OnRevert);
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	return true;
}
