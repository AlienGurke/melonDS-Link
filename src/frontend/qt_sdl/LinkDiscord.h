// The game in the Discord status (Rich Presence), with the same settings as in Azahar-Link.
// The same file in mGBA-Link and melonDS-Link; everything here belongs to the UI thread.
// GPL-3.0-or-later.
#pragma once

#include <QString>
#include <QStringList>

namespace Link
{
namespace Discord
{
struct Options
{
    bool on = false;          // anything in Discord at all
    bool showGame = true;     // the game's name
    bool onlyGame = true;     // its name in place of the emulator's
    bool hideIdle = false;    // nothing while no game runs
    bool cover = true;        // a picture of the game (else the emulator's logo): its cover ...
    bool icon = false;        // ... or its icon first
};

// appId: the emulator's application at Discord ("" = this build has none: no status, no menu);
// logo: the name of its picture there ("" = none)
void Init(const QString& appId, const QString& logo, const QString& emulator);
bool Available();
void SetOptions(const Options& o);
const Options& GetOptions();
// a game started (covers, icons: addresses to try in turn, the first one that exists is taken;
// what is chosen first, then the other kind),
// GameStopped: none runs any more
void GameStarted(const QString& title, const QStringList& covers, const QStringList& icons);
void GameStopped();
// from the link timer: what Discord answered
void Tick();
void Shutdown();
}
}
