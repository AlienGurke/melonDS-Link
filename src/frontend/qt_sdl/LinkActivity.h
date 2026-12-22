// melonDS Link: play time on this PC, for Dashboard-Link.
//
// The same format as Azahar-Link (one file per emulator, shared pc.txt and titles.txt):
//   %APPDATA%\3DS-Link\activity\pc-<id>\melonds.bin
//   header "3DSLPCPL", u32 version 1, u32 entry size 24
//   entry: u64 title id, u32 start (local time, seconds since 1.1.2000), u32 seconds played,
//          u32 game code, u16 flags (1 = with a 3DS, 2 = ended normally), u16 reserved
// A DS game gets the title id 00048004 + its game code (as on the 3DS for DS titles), so
// Dashboard-Link can put it together with the 3DS's own log. Pauses are not counted.

#pragma once

#include <cstdint>
#include <string>

namespace melonDS::NDSCart { class CartCommon; }

namespace Link::Activity
{

void SetEnabled(bool on);
bool Enabled();
std::string Folder();
// writes dashboard.html (Dashboard-Link with everything in "activity" inside) next to
// "activity" and opens it in the browser; returns an error text, empty when it worked
std::string OpenDashboard();

// called by the emulation thread on every loop: the running cart (nullptr = none) and
// whether the game runs right now
void Frame(const melonDS::NDSCart::CartCommon* cart, bool running);
// the session ends (melonDS closes)
void End();

// the game in the slot, for the Discord status (number: another one each time it changes)
struct Game { std::string title, code; uint32_t number = 0; };
Game CurrentGame();

// The game running now (0 = none / paused): told to the 3DS (LINK_CMD_PLAYING).
uint64_t PlayingTid();
// The 3DS's answer: 1 = it notes the game in its own Activity Log (played with the 3DS is the
// 3DS's play time - this PC counts nothing then), 0 = this PC counts it, -1 = not known yet.
// The answer belongs to that game (an answer for another one does not count); kEveryGame: for
// all (an older 3DS app that does not note games: this PC counts them).
constexpr uint64_t kEveryGame = ~0ull;
void Set3dsLogs(uint64_t titleId, int logs);

// "Send play time to the 3DS" (on by default): this PC's folder goes to the 3DS when it is
// connected (LinkActivitySync.h)
void SetSend(bool on);
// what the exchange with the 3DS needs to know about this PC
struct SyncInfo { std::string root, pcId, pcName; bool send = true; };
SyncInfo SyncConfig();

}
