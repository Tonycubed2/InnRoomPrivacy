# Do Not Disturb - Inn Room Privacy

A Skyrim SE/AE SKSE plugin by tonycubed2. A room you rent at an inn is yours alone.

## What it does

When you rent a room from an innkeeper and walk into it:

- **Strangers leave.** Every NPC in the room who is not your follower is sent out at once, and stays out for 7 game hours. They wait at a seat outside the room. Anyone who walks in later while the room is yours is sent out the same way.
- **The room is measured, not guessed.** The mod walks the floor from the bed to the walls, so rooms with open sides (the Bannered Mare balcony rooms) and rooms with doorways both work. Only the bed's own floor counts: people downstairs are left alone.
- **The door locks behind them.** Once the strangers are out, the room door is closed and locked. It opens by itself for you, and for a follower who is coming in.
- **Followers stay with you.** Followers, summons and anyone in combat are never sent out. Your followers are kept in the room and wait at its chair; when Sleep In Bed sends one to bed, she is left to it.
- **Nether's Follower Framework:** its tavern quest, which sends followers out of your room to the serving wench, is stopped while the room is yours.
- **When the rent runs out**, everyone is released and the door gets its own lock state back.

## Requirements

- SKSE64
- Address Library for SKSE Plugins

## Files

- `InnRoomPrivacy.esp` (ESL-flagged) and `Seq/InnRoomPrivacy.seq`: factions, the quest and the packages the DLL uses. The plugin is made by `tools/make_esp.py`.
- `SKSE/Plugins/InnRoomPrivacy.dll`
- `SKSE/Plugins/InnRoomPrivacy.ini`: room size limits, keep-away hours, door locking, messages.
- `SKSE/Plugins/InnRoomPrivacy_Rooms.ini`: one section per rented bed. The mod writes what it measured there; you can set a room's area or door by hand. Ships with hand-set areas for the Bannered Mare and the Windpeak Inn.

## Logs

`Documents\My Games\Skyrim Special Edition\SKSE\InnRoomPrivacy.log` is the current game session. The 4 sessions before it are kept as `InnRoomPrivacy.1.log` (the last one) to `InnRoomPrivacy.4.log` (the oldest), so starting the game again does not wipe the log of a problem.

## How rented rooms are found

The vanilla `RentRoomScript` on each innkeeper has a `Bed` property, and renting makes that bed player-owned for the rent time. The plugin reads that property, so it only acts on beds you actually paid for.

## Known limits

- Between paying for the room and walking into it, your followers do what their own framework tells them, so they can wander into the main hall. Once the room is yours they come back.
- In inns where the room has real walls, the measured room can still reach a little past a doorway. A room can be fixed by hand in `InnRoomPrivacy_Rooms.ini`.

## Building

Visual Studio 2022 and CommonLibSSE-NG: `cmake --preset vs2022-windows`, then `cmake --build build --config Release`. Make the plugin with `python tools/make_esp.py InnRoomPrivacy.esp`.

## License

GPL-3.0-or-later with the Modding Exception and the GPL-3.0 Linking Exception (with Corresponding Source): the DLL statically links CommonLibSSE NG 16.2.0, which is licensed that way. See `LICENSE`, `CommonLibSSE-NG-EXCEPTIONS.txt` and `THIRD-PARTY-NOTICES.txt` (the other libraries: Hacker Disassembler Engine 64, SimpleIni, spdlog, {fmt}, DirectXTK, Xbyak). The release zip carries all three as `InnRoomPrivacy_*.txt`.

<!-- gpl-notice -->
## License and copyright

Copyright (C) 2026 tonycubed2

Inn Room Privacy is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details: `LICENSE` in this repository, or https://www.gnu.org/licenses/gpl-3.0.html.

It is built with CommonLibSSE NG, which is licensed under GPL-3.0-or-later WITH the Modding Exception AND the GPL-3.0 Linking Exception (with Corresponding Source), so the plugin is distributed under GPL-3.0. Its complete source code is this repository: https://github.com/Tonycubed2/InnRoomPrivacy
