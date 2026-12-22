// The game in the Discord status, see LinkDiscord.h
// GPL-3.0-or-later.
#include "LinkDiscord.h"

#include <QDateTime>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QUrl>

#include <memory>

#include "LinkSession.h"
#include "discord_rpc.h"

namespace Link
{
namespace Discord
{
namespace
{
constexpr int kMaxText = 128;   // Discord takes no status at all if a text is longer
constexpr int kMaxUrl = 256;    // ... or an address

QString appId, logo, emulator;
Options opts;
bool inited = false;
bool dirty = false;             // to send with the next tick (settings and games change in bursts)

bool running = false;
QString title;
QStringList coverList, iconList; // of the game that runs
QStringList covers;             // not tried yet
QString cover;                  // the one that exists
bool coverRefused = false;      // Discord did not take a status with it
qint64 since = 0;

std::unique_ptr<QNetworkAccessManager> net;
QPointer<QNetworkReply> asking;

// counted in characters, and none cut in half
QString shortened(QString s)
{
    if (s.size() > kMaxText)
    {
        s.truncate(kMaxText - 3);
        if (s.at(s.size() - 1).isHighSurrogate()) s.chop(1);
        s += QStringLiteral("...");
    }
    return s;
}

void onError(int code, const char* message)
{
    Session::Log("discord: error " + std::to_string(code) + " " + (message ? message : ""));
    if (!cover.isEmpty() && !coverRefused)
    {
        // (once more without the picture: better a status without it than none)
        coverRefused = true;
        dirty = true;
    }
}

void stopAsking()
{
    if (asking)
    {
        asking->disconnect();
        asking->abort();
        asking->deleteLater();
    }
    asking.clear();
}

void newPicture()
{
    stopAsking();
    covers = opts.icon ? iconList + coverList : coverList + iconList;
    cover.clear();
    coverRefused = false;
}

// Is there a cover? Discord would show a broken picture otherwise.
void askNext()
{
    if (asking || !cover.isEmpty() || !running || !opts.on || !opts.cover || !opts.showGame) return;
    while (!covers.isEmpty() && covers.first().size() > kMaxUrl) covers.removeFirst();
    if (covers.isEmpty()) return;
    const QString url = covers.takeFirst();
    if (!net) net = std::make_unique<QNetworkAccessManager>();
    QNetworkRequest req{QUrl(url)};
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    req.setTransferTimeout(10000);
#endif
    asking = net->head(req);
    QObject::connect(asking.data(), &QNetworkReply::finished, asking.data(), [url, reply = asking.data()]
    {
        const bool there = reply->error() == QNetworkReply::NoError &&
                           reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
        reply->deleteLater();
        asking.clear();
        Session::Log("discord: picture " + url.toStdString() + (there ? " taken" : " not there: " + reply->errorString().toStdString()));
        if (there)
        {
            cover = url;
            dirty = true;
        }
        else
            askNext();
    });
}

void send()
{
    if (!running && opts.hideIdle)
    {
        Discord_ClearPresence();
        return;
    }
    const bool game = running && opts.showGame && !title.isEmpty();
    const bool only = game && opts.onlyGame;
    const bool picture = game && opts.cover && !cover.isEmpty() && !coverRefused;
    const QByteArray name = shortened(title).toUtf8();
    const QByteArray emu = emulator.toUtf8();
    const QByteArray url = cover.toUtf8();
    const QByteArray mark = logo.toUtf8();

    DiscordRichPresence p{};
    if (only)
        p.name = name.constData();
    else if (game)
        p.details = name.constData();
    if (picture)
    {
        p.largeImageKey = url.constData();
        p.largeImageText = name.constData();
        if (!only && !mark.isEmpty())
        {
            p.smallImageKey = mark.constData();
            p.smallImageText = emu.constData();
        }
    }
    else if (!mark.isEmpty())
    {
        p.largeImageKey = mark.constData();
        p.largeImageText = only ? name.constData() : emu.constData();
    }
    p.startTimestamp = since;
    p.instance = 1;
    Discord_UpdatePresence(&p);
}
}

void Init(const QString& id, const QString& logoKey, const QString& emulatorName)
{
    appId = id;
    logo = logoKey;
    emulator = emulatorName;
    since = QDateTime::currentSecsSinceEpoch();
}

bool Available() { return !appId.isEmpty(); }

const Options& GetOptions() { return opts; }

void SetOptions(const Options& o)
{
    const bool otherPicture = running && o.icon != opts.icon;
    opts = o;
    if (!Available()) return;
    if (otherPicture) newPicture();
    if (opts.on && !inited)
    {
        DiscordEventHandlers handlers{};
        handlers.errored = onError;
        Discord_Initialize(appId.toUtf8().constData(), &handlers, 0, nullptr);
        inited = true;
    }
    else if (!opts.on && inited)
        Shutdown();
    dirty = true;
    askNext();
}

void GameStarted(const QString& name, const QStringList& gameCovers, const QStringList& gameIcons)
{
    running = true;
    title = name.trimmed();
    coverList = gameCovers;
    iconList = gameIcons;
    newPicture();
    since = QDateTime::currentSecsSinceEpoch();
    dirty = true;
    askNext();
}

void GameStopped()
{
    if (!running) return;
    stopAsking();
    running = false;
    title.clear();
    coverList.clear();
    iconList.clear();
    covers.clear();
    cover.clear();
    since = QDateTime::currentSecsSinceEpoch();
    dirty = true;
}

void Tick()
{
    if (!inited) return;
    Discord_RunCallbacks();
    if (dirty)
    {
        dirty = false;
        send();
    }
}

void Shutdown()
{
    stopAsking();
    if (inited)
    {
        inited = false;
        Discord_ClearPresence();
        Discord_Shutdown();
    }
}
}
}
