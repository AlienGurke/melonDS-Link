// melonDS Link: play time on this PC - see LinkActivity.h

#include <mutex>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <atomic>
#include <chrono>
#include <cstring>
#include <QDateTime>
#include <QDesktopServices>
#include <QDirIterator>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextStream>

#include "NDSCart.h"
#include "NDS_Header.h"
#include "LinkActivity.h"
#include "LinkClient.h"
#include "LinkLang.h"
#include "LinkActivitySync.h"

namespace Link::Activity
{

namespace
{

using melonDS::u8;
using melonDS::u16;
using melonDS::u32;
using melonDS::u64;

constexpr char kMagic[8] = {'3', 'D', 'S', 'L', 'P', 'C', 'P', 'L'};
constexpr u32 kVersion = 2;
constexpr u32 kEntrySize = 32;   // version 1 had 24 (no console id): such a file is converted
constexpr u16 kFlagWith3ds = 1;  // played with the 3DS (connected the whole session)
constexpr u16 kFlagClosed = 2;

// Time while the PC is awake: std::chrono::steady_clock goes on in standby on Windows, so a night
// with the laptop closed and a game open counted as play time
struct AwakeClock
{
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<AwakeClock>;
    static constexpr bool is_steady = true;
    static time_point now()
    {
#ifdef _WIN32
        ULONGLONG t = 0;   // (100 ns)
        QueryUnbiasedInterruptTime(&t);
        return time_point(std::chrono::duration_cast<duration>(std::chrono::duration<long long, std::ratio<1, 10000000>>((long long)t)));
#else
        return time_point(std::chrono::duration_cast<duration>(std::chrono::steady_clock::now().time_since_epoch()));
#endif
    }
};
using Clock = AwakeClock;

std::atomic<bool> enabled{true};
std::atomic<bool> sendOn{true};
std::atomic<u64> playing{0};
std::atomic<int> logs3ds{-1};
std::atomic<u64> logsTid{0};   // the game the answer is for
// how the open session is kept: on this PC, with the 3DS (the 3DS does not note it itself),
// or not here at all (the 3DS notes it)
enum class Mode { Pc, With3ds, OnThe3ds };
Mode mode = Mode::Pc;
const melonDS::NDSCart::CartCommon* playingCart = nullptr;
u64 playingCartTid = 0;

// only touched by the emulation thread
const melonDS::NDSCart::CartCommon* lastCart = nullptr;
u64 curTid = 0;
u32 curCode = 0;
std::string curName;
bool open = false;
qint64 offset = -1;
u32 seconds = 0;
bool running = false;
Clock::time_point runStart;
Clock::time_point lastWrite;
u16 flags = 0;

QString RootDir()
{
#ifdef _WIN32
    QString base = qEnvironmentVariable("APPDATA");
#else
    QString base = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
#endif
    return base + "/3DS-Link";
}

// this PC's id: kept next to (not in) "activity", which also holds copies from other PCs
// (shared with Azahar-Link)
QString PcId()
{
    static std::mutex idLock;
    static QString id;
    std::lock_guard<std::mutex> l(idLock);   // (asked for by several threads)
    if (!id.isEmpty()) return id;
    QFile f(RootDir() + "/pc-id.txt");
    if (f.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        id = QString::fromUtf8(f.readAll()).trimmed().toUpper();
        f.close();
    }
    if (id.size() != 16)
    {
        id.clear();
        // the first version kept it in activity/pc.txt
        QFile old(QString::fromStdString(Folder()) + "/pc.txt");
        if (old.open(QIODevice::ReadOnly | QIODevice::Text))
            while (!old.atEnd())
            {
                const QString line = QString::fromUtf8(old.readLine()).trimmed();
                if (line.startsWith("id=")) id = line.mid(3).trimmed().toUpper();
            }
        if (id.size() != 16)
            id = QString("%1").arg(QRandomGenerator::system()->generate64(), 16, 16, QLatin1Char('0')).toUpper();
        QDir().mkpath(RootDir());
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) f.write(id.toUtf8() + "\n");
    }
    return id;
}

// activity/pc-<id>: only this PC writes here
QString OwnDir()
{
    const QString dir = QString::fromStdString(Folder()) + "/pc-" + PcId();
    QDir().mkpath(dir);
    return dir;
}

// the first version wrote straight into "activity": moved into this PC's folder (only renamed)
void MoveOldFiles()
{
    static bool done = false;
    if (done) return;
    done = true;
    const QString from = QString::fromStdString(Folder()), to = OwnDir();
    for (const char* name : {"pc.txt", "titles.txt", "azahar.bin", "melonds.bin"})
    {
        const QString a = from + "/" + name, b = to + "/" + name;
        if (QFile::exists(a) && !QFile::exists(b)) QFile::rename(a, b);
    }
}

QString FileName() { return OwnDir() + "/melonds.bin"; }

u32 LocalSeconds()
{
    const QDateTime now = QDateTime::currentDateTime();
    return (u32)(now.toSecsSinceEpoch() + now.offsetFromUtc() - 946684800);
}

bool Connected() { return Link::Get().GetState() == Link::State::Connected; }

void EnsurePcFile()
{
    MoveOldFiles();
    const QString path = OwnDir() + "/pc.txt";
    if (QFile::exists(path)) return;
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) return;
    QTextStream out(&f);
    out << "# this PC for Dashboard-Link / 3DS Link - the name can be changed, the id not\n";
    out << "id=" << PcId() << "\n";
    out << "name=" << QSysInfo::machineHostName() << "\n";
}

void NoteTitle(u64 tid, const std::string& name)
{
    if (tid == 0 || name.empty()) return;
    const QString path = OwnDir() + "/titles.txt";
    const QString key = QString("%1").arg(tid, 16, 16, QLatin1Char('0')).toUpper();
    QFile f(path);
    if (f.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        while (!f.atEnd())
            if (QString::fromUtf8(f.readLine()).startsWith(key + '\t')) return;
        f.close();
    }
    if (f.open(QIODevice::Append | QIODevice::Text))
        f.write((key + '\t' + QString::fromStdString(name) + '\n').toUtf8());
}

u32 SecondsNow()
{
    u32 s = seconds;
    if (running)
        s += (u32)std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - runStart).count();
    return s;
}

void Update(bool closing)
{
    if (!open || offset < 0) return;
    if (closing) flags |= kFlagClosed;
    lastWrite = Clock::now();
    QFile f(FileName());
    if (!f.open(QIODevice::ReadWrite)) return;
    const u32 s = SecondsNow();
    f.seek(offset + 12);
    f.write((const char*)&s, 4);
    f.seek(offset + 20);
    f.write((const char*)&flags, 2);
    const u64 console = ActivitySync::ConsoleId();
    if ((flags & kFlagWith3ds) && console != 0)
    {
        f.seek(offset + 24);
        f.write((const char*)&console, 8);
    }
}

// a file of the first version (24-byte entries): the same entries, now with room for the
// console (0 = not known)
bool Convert(QFile& f)
{
    f.seek(12);
    u32 size = 0;
    if (f.read((char*)&size, 4) != 4 || size == kEntrySize) return true;
    if (size != 24) return false;   // (damaged or newer: left alone)
    f.seek(16);
    const QByteArray old = f.readAll();
    QByteArray out(kMagic, 8);
    out.append((const char*)&kVersion, 4);
    out.append((const char*)&kEntrySize, 4);
    for (qsizetype o = 0; o + size <= old.size(); o += size)
    {
        QByteArray e = old.mid(o, 24);
        e.append(QByteArray(kEntrySize - 24, '\0'));
        out.append(e);
    }
    f.seek(0);
    return f.write(out) == out.size() && f.resize(out.size());
}

bool Append()
{
    QFile f(FileName());
    if (!f.open(QIODevice::ReadWrite)) return false;
    char head[16];
    if (f.size() < 16 || f.read(head, 16) != 16 || memcmp(head, kMagic, 8) != 0)
    {
        if (f.size() >= 16) return false;   // not a file of ours: never touched
        f.resize(0);
        f.write(kMagic, 8);
        f.write((const char*)&kVersion, 4);
        f.write((const char*)&kEntrySize, 4);
    }
    if (!Convert(f)) return false;
    offset = 16 + (f.size() - 16) / kEntrySize * kEntrySize;   // a cut-off last entry is overwritten
    char e[kEntrySize] = {};
    const u32 start = LocalSeconds();
    memcpy(e, &curTid, 8);
    memcpy(e + 8, &start, 4);
    memcpy(e + 16, &curCode, 4);
    memcpy(e + 20, &flags, 2);
    f.seek(offset);
    return f.write(e, kEntrySize) == kEntrySize && f.resize(offset + kEntrySize);
}

// game code as the 3DS writes it into DS title ids: the four letters, first one highest
void ReadCart(const melonDS::NDSCart::CartCommon* cart)
{
    curTid = 0;
    curCode = 0;
    curName.clear();
    if (!cart) return;
    const auto& h = cart->GetHeader();
    const u32 code = (u32)(u8)h.GameCode[0] << 24 | (u32)(u8)h.GameCode[1] << 16 |
                     (u32)(u8)h.GameCode[2] << 8 | (u32)(u8)h.GameCode[3];
    if (code == 0) return;
    curCode = code;
    curTid = 0x0004800400000000ULL | code;
    if (const melonDS::NDSBanner* b = cart->Banner())
    {
        QString t = QString::fromUtf16(b->EnglishTitle, 128);
        t = t.left(t.indexOf(QChar(0)) < 0 ? 128 : t.indexOf(QChar(0)));
        curName = t.section('\n', 0, 0).trimmed().toStdString();
    }
    if (curName.empty())
        curName = QString::fromLatin1(h.GameTitle, strnlen(h.GameTitle, 12)).trimmed().toStdString();
    // its icon (once), so the dashboard shows it like the 3DS does: the banner as in the ROM
    if (const melonDS::NDSBanner* b = cart->Banner())
    {
        const QString dir = OwnDir() + "/icons";
        const QString path = dir + "/" + QString("%1").arg(curTid, 16, 16, QLatin1Char('0')).toUpper() + ".bnr";
        if (!QFile::exists(path))
        {
            QDir().mkpath(dir);
            QFile f(path);
            if (f.open(QIODevice::WriteOnly)) f.write((const char*)b, 0x840);   // version 1: icon + 6 titles
        }
    }
}

Mode CurrentMode()
{
    if (!Connected()) return Mode::Pc;
    // not known yet (or an answer for another game): nothing is counted for the moment - the
    // answer comes within a second
    if (logsTid.load() != curTid && logsTid.load() != kEveryGame) return Mode::OnThe3ds;
    return logs3ds.load() == 0 ? Mode::With3ds : Mode::OnThe3ds;
}

// a new part of the session in the current way (an entry unless the 3DS notes it)
bool Begin()
{
    mode = CurrentMode();
    seconds = 0;
    offset = -1;
    if (mode == Mode::OnThe3ds) return true;
    flags = mode == Mode::With3ds ? kFlagWith3ds : 0;
    return Append();
}

void Run()
{
    if (!open)
    {
        EnsurePcFile();
        NoteTitle(curTid, curName);
        if (!Begin()) return;
        open = true;
    }
    if (!running)
    {
        running = true;
        runStart = Clock::now();
        Update(false);
    }
}

// more than half an hour since the game last ran (standby, a long pause): what comes now is a
// session of its own - it all counted for the day the first one began
int64_t runSeen = 0;   // when the game was last seen running (the clock, in seconds)

// The 3DS came or went while the game runs: the session ends there and a new one begins,
// so time with the 3DS counts as the 3DS's and the rest as this PC's.
void Split(bool longBreak)
{
    if (!open || (CurrentMode() == mode && !longBreak)) return;
    const bool wasRunning = running;
    seconds = SecondsNow();
    running = false;
    if (offset >= 0 && seconds == 0)
    {
        // nothing played in that part: its entry goes again
        QFile f(FileName());
        if (f.open(QIODevice::ReadWrite) && f.size() == offset + kEntrySize) f.resize(offset);
        offset = -1;
    }
    Update(true);
    if (!Begin()) { open = false; offset = -1; return; }
    if (wasRunning) { running = true; runStart = Clock::now(); }
    Update(false);
}

void Hold()
{
    if (!open || !running) return;
    seconds = SecondsNow();
    running = false;
    Update(false);
}

}

void SetEnabled(bool on) { enabled = on; }
bool Enabled() { return enabled; }

std::string Folder()
{
    const QString dir = RootDir() + "/activity";
    QDir().mkpath(dir);
    return dir.toStdString();
}

void SetSend(bool on) { sendOn = on; }

SyncInfo SyncConfig()
{
    EnsurePcFile();
    SyncInfo s;
    s.root = Folder();
    s.pcId = PcId().toStdString();
    s.send = sendOn;
    s.pcName = QSysInfo::machineHostName().toStdString();
    QFile f(OwnDir() + "/pc.txt");
    if (f.open(QIODevice::ReadOnly | QIODevice::Text))
        while (!f.atEnd())
        {
            const QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.startsWith("name=") && line.size() > 5) s.pcName = line.mid(5).toStdString();
        }
    return s;
}

std::string OpenDashboard()
{
    QFile tpl(":/link/dashboard.html");
    if (!tpl.open(QIODevice::ReadOnly)) return "no dashboard in this build";
    QByteArray html = tpl.readAll();
    EnsurePcFile();
    // every file in "activity" (this PC, copies of other PCs and of the 3DS), as base64
    // (the running session is at most 30 s behind)
    const QString root = QString::fromStdString(Folder());
    QByteArray json = "{";
    QDirIterator it(root, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        const QString path = it.next();
        const QString name = it.fileName();
        if (name.contains("-initial") || name.contains("-copy") || it.fileInfo().size() > 32 * 1024 * 1024) continue;
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) continue;
        const QString rel = "activity/" + QDir(root).relativeFilePath(path);
        if (json.size() > 1) json += ',';
        json += '"' + rel.toUtf8().replace('\\', "\\\\").replace('"', "\\\"") + "\":\"" + f.readAll().toBase64() + '"';
    }
    json += '}';
    const int head = html.indexOf("<head>");
    html.insert(head < 0 ? 0 : head + 6, "<script>window.__LINK_FILES__=" + json + ";</script>");
    const QString out = RootDir() + "/dashboard.html";
    QFile o(out);
    if (!o.open(QIODevice::WriteOnly) || o.write(html) != html.size()) return "could not write " + out.toStdString();
    o.close();
    QDesktopServices::openUrl(QUrl::fromLocalFile(out));
    return {};
}

uint64_t PlayingTid() { return playing.load(); }

namespace
{
std::mutex gameLock;
Game game;

// the title on the DS menu: "Pokémon\nGoldene Edition\nHeartGold\nNintendo" - all but the last
// line (the publisher)
QString BannerTitle(const char16_t* text)
{
    QString t = QString::fromUtf16(text, 128);
    const int end = t.indexOf(QChar(0));
    if (end >= 0) t.truncate(end);
    QStringList lines;
    for (const QString& l : t.split('\n'))
        if (!l.trimmed().isEmpty()) lines << l.trimmed();
    if (lines.size() > 1) lines.removeLast();
    return lines.join(' ');
}

void NoteGame(const melonDS::NDSCart::CartCommon* cart)
{
    Game g;
    if (cart)
    {
        const auto& h = cart->GetHeader();
        for (const char c : h.GameCode)
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) g.code += c;
        if (const melonDS::NDSBanner* b = cart->Banner())
        {
            QString t = Link::Language() == "de" ? BannerTitle(b->GermanTitle) : QString();
            if (t.isEmpty()) t = BannerTitle(b->EnglishTitle);
            g.title = t.toStdString();
        }
        if (g.title.empty()) g.title = QString::fromLatin1(h.GameTitle, strnlen(h.GameTitle, 12)).trimmed().toStdString();
    }
    std::lock_guard<std::mutex> l(gameLock);
    g.number = game.number + 1;
    game = g;
}
}

Game CurrentGame()
{
    std::lock_guard<std::mutex> l(gameLock);
    return game;
}
void Set3dsLogs(uint64_t titleId, int v) { logs3ds = v; logsTid = titleId; }

void Frame(const melonDS::NDSCart::CartCommon* cart, bool isRunning)
{
    // the game running now, for the 3DS (it notes it itself) - also with recording off
    if (cart != playingCart)
    {
        playingCart = cart;
        playingCartTid = 0;
        if (cart)
        {
            const auto& h = cart->GetHeader();
            const u32 code = (u32)(u8)h.GameCode[0] << 24 | (u32)(u8)h.GameCode[1] << 16 |
                             (u32)(u8)h.GameCode[2] << 8 | (u32)(u8)h.GameCode[3];
            if (code) playingCartTid = 0x0004800400000000ULL | code;
        }
        NoteGame(cart);
    }
    playing = isRunning ? playingCartTid : 0;
    if (!enabled)
    {
        End();
        lastCart = nullptr;
        return;
    }
    if (cart != lastCart)
    {
        End();
        lastCart = cart;
        ReadCart(cart);
    }
    if (curTid == 0) return;
    const int64_t wall = isRunning ? (int64_t)QDateTime::currentSecsSinceEpoch() : 0;
    Split(isRunning && runSeen != 0 && wall - runSeen > 1800);
    if (isRunning) runSeen = wall;
    if (isRunning) Run();
    else Hold();
    if (open && running && Clock::now() - lastWrite >= std::chrono::seconds(30))
        Update(false);
}

void End()
{
    if (!open) return;
    ActivitySync::MarkDirty();   // to the 3DS soon
    seconds = SecondsNow();
    running = false;
    Update(true);
    open = false;
    offset = -1;
}

}
