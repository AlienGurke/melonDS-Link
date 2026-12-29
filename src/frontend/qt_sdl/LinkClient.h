/*
    melonDS Link - PC side client for the 3DS-Link homebrew (github.com/AlienGurke/3DS-Link).

    One global client (instance 0 uses it). A worker thread keeps the TCP
    control connection and the UDP input stream alive; the emulator thread
    only reads the latest input snapshot, so it never blocks on the network.
*/

#ifndef MELONDS_LINKCLIENT_H
#define MELONDS_LINKCLIENT_H

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "LinkProto.h"
#include "LinkH264.h"

namespace Link
{

enum class State
{
    Disconnected,
    Connecting,
    Connected,
};

// kinds of on-screen messages; each can be switched off in melonDS (errors always show)
enum class Note
{
    Always = 0,
    Connection,   // connected / lost / disconnected
    Save,         // save written to the 3DS
    Rom,          // ROM copied
    Screenshot,   // screenshot saved
    Pause,        // paused / continues / ended from the 3DS
    Battery,      // battery hints
    Count
};
// is this kind of message shown (setting); thread-safe
bool NoteShown(Note n);
void SetNoteShown(Note n, bool shown);

struct LaunchRequest
{
    std::string romPath;      // on the 3DS SD card, e.g. /roms/nds/Game.nds
    std::string savePath;     // on the 3DS SD card (may not exist yet)
    uint64_t romSize = 0;
};

struct InputSnapshot
{
    bool valid = false;        // a recent packet exists
    uint32_t keys = 0;         // raw 3DS HID keys
    int16_t cpadX = 0, cpadY = 0;
    uint16_t touchX = 0, touchY = 0;
    int16_t cstickX = 0, cstickY = 0;
    uint16_t dsTouchX = 0, dsTouchY = 0;
    uint32_t flags = 0;        // LINK_INPUT_*
};

class TilePool;   // helper threads for the BC1 tiles (LinkClient.cpp)

class Client
{
public:
    Client();
    ~Client();

    // start connecting in the background (returns immediately)
    /// `others`: the saved 3DS - while `host` does not answer, the next one of them is tried
    /// (every 3 tries)
    void Connect(const std::string& host, const std::vector<std::string>& others = {});
    void Disconnect();

    State GetState() const { return state.load(); }
    // counts up on every successful (re)connect
    uint32_t ConnectionCount() const { return connectCount.load(); }
    // another game runs (or none): the picture thread forgets the last picture, so it never
    // goes to the 3DS again (a key frame asked for while the next game loaded sent it)
    void GameChanged() { videoGameChanged = true; }
    std::string GetHost();

    // latest input from the 3DS; invalid if nothing arrived for 500 ms
    InputSnapshot GetInput();

    // DS screens for the 3DS. `bottom` and `top` are 256x192, 32 bit per pixel (`top` may
    // be null: not captured); bgra=true: bytes B,G,R,A (software renderer), false: R,G,B,A
    // (OpenGL). emuFrame: the emulated frame they belong to (counts up by one per frame).
    // Cheap: converts and hands the frame to the sender thread.
    void SubmitScreens(const uint32_t* bottom, const uint32_t* top, bool bgra, uint64_t emuFrame);

    // settings (3DS Link menu)
    std::atomic<bool> optionTile20 { false };   // 20 pictures a second for 30 fps games too
    std::atomic<int> wifiPrio { 0 };            // the picture's WiFi class: 0 video, 1 background, 2 normal
    std::atomic<bool> optionH264 { true };      // bottom screen as H.264 on a New 3DS
    /// "Look for the 3DS on the network when it does not answer" (off by default)
    std::atomic<bool> optionFind { false };
    /// the 3DS was found at another address (called from the worker thread, with its console)
    void SetOnHostFound(std::function<void(const std::string& host, const std::string& console)> f)
    {
        std::lock_guard<std::mutex> lock(hostMutex);
        onHostFound = std::move(f);
    }
    /// addresses and consoles known here: a found 3DS among them wins
    void SetKnownHosts(const std::vector<std::string>& hosts, const std::vector<std::string>& consoles)
    {
        std::lock_guard<std::mutex> lock(hostMutex);
        knownHosts = hosts;
        knownConsoles = consoles;
    }
    // this build can send H.264 (OpenH264 is in it)
    static bool H264Available() { return H264Encoder::Available(); }
    bool WantsVideo() const { return state.load() == State::Connected && videoWanted.load() && (!bottomOff.load() || WantsTop()) && !lidClosed.load() && !idle.load(); }
    // the 3DS shows the top screen as well (New 3DS, H.264)
    bool WantsTop() const { return topWanted.load() && (h264Capable.load() || tileTop.load()); }
    std::atomic<int> topQuality { 1 };          // sharper / balanced (default) / smoother

    // messages for the on-screen display (connected, lost, ...)
    bool PopMessage(std::string& msg);

    // synchronous request on the control channel (thread-safe, blocking).
    // returns false on transport errors; `status` gets the LinkStatus.
    bool Request(uint16_t cmd, const void* payload, uint32_t len,
                 uint16_t& status, std::vector<uint8_t>* out = nullptr);

    // like Request, but returns -1 at once if the connection is busy;
    // 1 = done, 0 = transport error
    int TryRequest(uint16_t cmd, const void* payload, uint32_t len,
                   uint16_t& status, std::vector<uint8_t>* out = nullptr);

    // convenience wrappers for later steps (saves / ROMs)
    bool Stat(const std::string& path, uint64_t& size, bool& isDir);
    // the same with what the 3DS said: 1 = there, 0 = not there (LINK_ERR_NOTFOUND only),
    // -1 = no answer or another error (then nothing is known about the file)
    int StatStatus(const std::string& path, uint64_t& size, bool& isDir);
    // paths the link never writes to on the 3DS (3DS title data: the save of
    // 0004000000185A00 must never be overwritten)
    static bool ProtectedPath(const std::string& path);
    bool Read(const std::string& path, uint64_t offset, uint32_t length, std::vector<uint8_t>& out);
    bool Write(const std::string& path, uint64_t offset, const void* data, uint32_t length, bool create);
    bool SetStatusText(const std::string& text);
    bool Replace(const std::string& from, const std::string& to);

    // read a big file as one continuous stream; `sink` gets the data piece by
    // piece and may return false to cancel. Returns the number of bytes
    // received (on failure: what arrived before the error, to resume from).
    // compressed=true: the 3DS packs the data (LZ4, padding as fill blocks)
    uint64_t ReadStream(const std::string& path, uint64_t offset, uint64_t length,
                        const std::function<bool(const uint8_t*, size_t)>& sink, bool& ok,
                        bool compressed = true, bool skipPadding = false);

    // pure network speed test: the 3DS sends `megabytes` MB from RAM.
    // Returns false on errors; bytesPerSec gets the measured rate.
    bool SpeedTest(uint32_t megabytes, double& bytesPerSec);
    bool SpeedTest(const LinkTuning& settings, double& bytesPerSec);

    // send settings of the 3DS; the default is applied on every (re)connect
    bool SetTuning(const LinkTuning& t);
    void SetDefaultTuning(const LinkTuning& t) { std::lock_guard<std::mutex> l(tuneMutex); defaultTuning = t; }
    std::string GetStats();   // the 3DS transfer statistics as text

    // bytes that actually went over the WiFi during the last ReadStream
    uint64_t LastStreamWireBytes() const { return lastWireBytes.load(); }

    // a game the user picked on the 3DS (fetched in the background)
    bool TakeLaunchRequest(LaunchRequest& out);

    // a question with two answers on the 3DS (A / B). `text`: lines separated
    // by '\n', the last two are the labels for A and B. The answer arrives
    // through TakeAnswer (0 = A, 1 = B).
    bool Ask(uint32_t id, const std::string& text);
    void CancelAsk(uint32_t id);
    bool TakeAnswer(uint32_t id, int& choice);

    // language of the 3DS app: texts shown there (status, questions) use it
    std::string RemoteLanguage() { std::lock_guard<std::mutex> l(eventMutex); return remoteLang; }
    // a text in the language of the 3DS app
    std::string Tr3DS(const char* key);

    // the user asked for a screenshot on the 3DS (cleared by reading)
    // mode: LINK_SHOT_* (what the user chose on the 3DS)
    bool TakeScreenshotRequest(int& mode) { int m = screenshotWanted.exchange(-1); if (m < 0) return false; mode = m; return true; }
    bool TakeScreenshotRequest() { int m; return TakeScreenshotRequest(m); }

    // state of the console (kept after the connection is gone)
    struct ConsoleState
    {
        bool known = false;
        int battery = -1;      // percent, -1 = unknown
        int wifi = -1;         // 0..3, -1 = unknown
        bool charging = false;
        bool lidClosed = false;
    };
    ConsoleState GetConsoleState() { std::lock_guard<std::mutex> l(inputMutex); return console; }

    // settings made in melonDS that the 3DS app needs (LINK_OPT_*), with the time jump
    bool SetOptions(uint32_t opts);
    // the time jump of the DS clock in seconds (3DS Link > Clock; 0 = real time)
    std::atomic<int64_t> timeJump { 0 };
    std::atomic<int64_t> lastInputAt { 0 };   // (ms) the last input packet of the 3DS
    int64_t TimeJump() const { return timeJump.load(); }
    // the user wants the game ended / is back in the game (3DS menu)
    bool TakeStopRequest() { return stopWanted.exchange(false); }
    bool TakeResumeRequest() { return resumeWanted.exchange(false); }
    // save backups asked for on the 3DS: list them / load one (index + token of the list)
    bool TakeBackupListRequest(std::string& romPath);
    bool TakeRestoreRequest(std::string& romPath, int& index, uint32_t& token);

    // show a message in melonDS (thread-safe)
    void PostMessage(const std::string& msg, Note kind = Note::Always) { if (NoteShown(kind)) pushMessage(msg); }

private:
    void worker(std::string host);
    bool requestLocked(uint16_t cmd, const void* payload, uint32_t len,
                       uint16_t& status, std::vector<uint8_t>* out);
    void pushMessage(const std::string& msg);
    void closeSockets();
    void videoWorker();
    void sendTiles(const std::vector<uint16_t>& frame, uint32_t mode);
    void sendH264(const std::vector<uint16_t>& frame, uint32_t mode);
    void inputLoop(intptr_t sock, const void* helloAddr, std::atomic<bool>* run);
    void closeTcp();   // closes the control connection (sockMutex)
    static std::string markQos(intptr_t sock, const void* toSockaddrIn, bool voice, bool background);

    std::atomic<State> state { State::Disconnected };
    std::atomic<uint32_t> connectCount { 0 };
    std::atomic<bool> stopRequested { false };
    std::atomic<bool> pollWaiting { false };   // asking for events found the connection busy
    std::thread thread;

    std::mutex hostMutex;
    std::string currentHost;
    std::vector<std::string> knownHosts;
    std::vector<std::string> knownConsoles;   // "3ds-<id>" of the 3DS found before
    std::function<void(const std::string&, const std::string&)> onHostFound;
    std::vector<std::string> rotateHosts;   // the saved 3DS tried in turn (see Connect)

    std::mutex inputMutex;
    InputSnapshot lastInput;
    uint32_t lastPacketId = 0;
    bool lastPacketIdle = false;                // (of the packets for a waiting emulator)
    std::atomic<bool> slowRequest{false};       // waiting for the answer to a request that may take long
    int64_t lastPacketTime = 0;

    std::mutex msgMutex;
    std::deque<std::string> messages;

    std::mutex launchMutex;
    bool haveLaunch = false;
    LaunchRequest pendingLaunch;
    int pollEvents();   // 1 = asked (event or not), 0 = transport error, -1 = busy

    std::mutex eventMutex;
    bool haveAnswer = false;
    uint32_t answerId = 0;
    int answerChoice = 0;
    std::atomic<int> screenshotWanted { -1 };
    ConsoleState console;   // guarded by inputMutex
    std::atomic<bool> stopWanted { false };
    std::atomic<bool> resumeWanted { false };
    std::atomic<bool> videoWanted { true };   // bottom screen picture on (3DS setting)
    std::atomic<bool> bottomOff { false };    // ... off after all (LINK_INPUT_NOBOTTOM)
    std::atomic<bool> topWanted { false };    // the top screen too (LINK_INPUT_TOP)
public:
    std::atomic<bool> ffMute { false };       // no sound while fast forwarding (LINK_INPUT_FFMUTE)
    bool Waiting() const { return idle.load(); }   // another emulator is the active one on the 3DS
    std::atomic<bool> stateKnown { false };   // the 3DS has told its state (lid, menu) on this connection
    std::atomic<bool> menuPause { false };    // the 3DS Link menu is open: pause the game (LINK_INPUT_MENU)
private:
    std::atomic<int> topSize { 1 };           // the top DS screen on the 3DS: 0 1:1, 1 enlarged, 2 full screen
    std::atomic<bool> lidClosed { false };    // closed (and awake): nobody sees the picture
    std::atomic<bool> idle { false };         // Azahar is the active emulator on the 3DS
    std::atomic<uint32_t> options { 0 };      // LINK_OPT_* last sent
    bool busyTold = false;                    // "another one is connected" said once
    bool timeJumpTold = false;                // "time jump on the 3DS" said once
    bool lostByLid = false;                   // worker thread only
    std::string remoteLang = "en";
    bool haveBakList = false, haveRestore = false;
    std::string bakListRom, restoreRom;
    int restoreIndex = 0;
    uint32_t restoreToken = 0;

    // video: latest frame waiting to be sent + what the 3DS should have
    std::mutex videoMutex;                   // the receipts below
    std::mutex frameMutex;                   // the waiting frame
    std::condition_variable videoCv;
    std::vector<uint16_t> pendingFrame;     // 256x192 RGB565
    std::vector<uint16_t> pendingTop;       // the top screen (empty: not captured)
    uint64_t pendingEmuFrame = 0;
    bool framePending = false;
    bool videoWake = false;                 // (frameMutex) the video thread goes on at once
    std::atomic<uint32_t> framesOverwritten { 0 };  // came while the last one still waited
    std::atomic<bool> videoResync { true };  // resend everything (new connection)
    std::thread videoThread;
    // per tile: which picture content the 3DS shows (exact source pixels) and
    // in which quality (0 exact, 1 half, 2 quarter, 255 unknown -> resend)
    std::vector<uint16_t> shownSource;
    std::vector<uint8_t> tileLevel;
    std::vector<uint16_t> lastFrame;        // the newest picture (for repairs while nothing new comes)
    struct SentPacket
    {
        uint32_t seq;
        int64_t sentMs;
        std::vector<uint16_t> tiles;
        bool fec = false;       // parity after the frame: may still be rebuilt on the 3DS
        bool h264 = false;      // an H.264 packet (a loss costs a key frame)
        bool parity = false;    // an H.264 parity packet
        uint32_t frameEnd = 0;  // seq of the frame's last packet
        uint16_t index = 0, parts = 0;   // H.264 data packet: its place in the frame, of how many
    };
    std::deque<SentPacket> inFlight;        // sent, not yet confirmed by the 3DS
    // H.264 packets the receipts showed missing but that went again: waiting for their
    // receipt (video thread)
    std::deque<SentPacket> nackWait;
    uint32_t videoFrameId = 0;
    uint32_t videoSeq = 0;
    uint32_t refreshCursor = 0;
    uint32_t scanStart = 0;
    double budgetBytes = 1.5e6;             // data rate, bytes per second
    uint32_t statReceived = 0, statLost = 0;
    // latest receipt from the 3DS (guarded by videoMutex); every confirmed seq is kept in
    // the ring (the input thread fills it): a receipt covers only the last 64 packets
    bool ackNew = false;
    bool ackValid = false;
    uint32_t ackSeq = 0;
    uint64_t ackMask = 0;
    static constexpr uint32_t kAckRing = 4096;
    std::array<uint32_t, kAckRing> ackedRing {};
    void processAcks();
    uint8_t videoAddr[16] = {};             // sockaddr_in of the 3DS video port
    std::atomic<bool> haveVideoAddr { false };
    intptr_t echoSock = -1;                 // the echo goes out with the top WiFi priority (udpMutex)

    // what the 3DS understands (LINK_CMD_VIDEOCAPS)
    bool tileRs = false;                    // parity packets
    bool tileTs = false;                    // time stamps: it paces the pictures by them
    bool tileLz4 = false, tileLz4x = false; // LZ4 packed packets (x: with the packed size)
    std::atomic<bool> tileTop { false };    // the top screen as tiles too (LINK_VIDCAP_TILE_TOP)
    bool tileBc1 = false;                   // coarse tiles as BC1 (LINK_VIDCAP_TILE_BC1)
    bool tilesTopOn = false;                // the last tile picture held the top screen
    bool tilesBottomOn = true;              // ... and the bottom one
    std::atomic<bool> echoOk { false };     // it measures the input round trip
    std::atomic<uint32_t> emuClockOff { 0 };// our clock - the newest picture's time stamp

    // H.264 (New 3DS: hardware decoder), as in Azahar-Link: the DS picture in the middle
    // of the 3DS bottom screen (320x240), the rest black
    H264Encoder h264;
    std::atomic<bool> h264Capable { false };  // the picture goes as H.264 now
    std::atomic<bool> h264Supported { false };// the 3DS decodes H.264, we can encode it
    std::atomic<bool> h264Failed { false };   // it did not work this connection: tiles
    std::atomic<bool> h264ForceKey { false };
    std::atomic<bool> videoGameChanged { false };   // see GameChanged
    std::atomic<bool> h264KeyWanted { false };// the 3DS asks for a key frame (input packets)
    bool h264Rs = false;                      // the 3DS repairs with Reed-Solomon parity
    int64_t h264KeyMs = 0;                    // when the last key frame went out
    int64_t h264ChangedMs = 0;                // when the picture last changed
    bool h264Settled = true;                  // a key frame went out since it stands still
    bool h264LossSinceKey = true;             // a data packet the 3DS could not rebuild since the last key frame
    bool h264SecondKey = false;               // one more key frame right after the first
    // bits a second of picture data the encoder aims at (the parity comes on top), for the
    // frames a second it really gets (h264Fps) - see h264RateMax
    int h264Bitrate = 2'500'000;
    std::atomic<bool> h264NewConnection { false }; // back to the start rate (another WiFi, maybe)
    int h264Fps = 60;                         // frames a second the encoder is set to (SetFrameRate)
    int64_t h264FpsMs = 0;                    // ... since then
    double h264ContentGap = 1.0;              // DS frames between changed pictures, lately (2: 30 fps)
    uint64_t h264ChangedEmu = 0;              // the DS frame of the last changed picture
    // the data rate's judgement, about once a second: receipts' delay in that time (and the
    // usual one), picture data made, when it was last lowered
    int64_t rateWindowMs = 0, rateDelaySum = 0, rateDelayN = 0, rateCutMs = 0;
    double rateDelayBase = 0;
    int rateRiseN = 0;   // judgements in a row with the receipts clearly later than usual
    uint64_t rateDataBytes = 0;
    uint64_t statsRateCuts = 0, statsRateUps = 0;
    // the receipts stopped (a dropout of the WiFi): no new frames meanwhile, see sendH264
    uint32_t ackProgressSeq = 0;
    int64_t ackProgressMs = 0;                // when the receipts last went further (0: none yet)
    bool h264Stalled = false;
    bool h264Held = false;                    // a picture was held back meanwhile (it goes after)
    int64_t h264StallSince = 0;
    int64_t h264ProbeMs = 0;                 // when a packet last went again during it (probeStall)
    uint32_t statsProbes = 0;
    uint64_t statsStalls = 0, statsStallMs = 0, statsStallHeld = 0;
    double h264Pace = 3.0e6;                  // bytes a second a frame goes out at
    int h264Silent = 0;                       // statistics in a row in which the 3DS showed nothing
    std::vector<uint16_t> h264Last;
    std::vector<uint8_t> h264Yuv, h264Out;
    uint64_t statsKeys = 0, statsKeyAsks = 0;
    // why key frames went (for the log): the 3DS asked; the receipts showed a data packet it
    // could not rebuild and it did not ask; the picture stood still after a loss; a new
    // encoder (and the second key frame after it); anything else
    static constexpr uint32_t kKeyAsked = 1, kKeyReceipts = 2, kKeyStill = 4, kKeyEncoder = 8;
    std::atomic<uint32_t> h264KeyWhy { 0 };
    uint64_t statsKeysBy[5] = {};             // asked, receipts, still picture, new encoder, other
    // when the receipts first showed a data packet the 3DS could not rebuild since the last
    // key frame (0: none). The 3DS asks for a key frame itself (LINK_INPUT_NEEDKEY in every
    // input packet until one came): the receipts only stand in if no request came in 150 ms
    int64_t h264UnrepairedMs = 0;
    // H.264 packets lost (10 s): data (by where in its frame: first, middle, last third) and
    // parity (losing parity breaks nothing)
    uint64_t statsLostData = 0, statsLostParity = 0, statsLostPos[3] = {};
    // with the top screen (as in Azahar-Link): the picture as the 3DS's screens (see sendH264)
    std::vector<uint16_t> topFrame, lastTop, tallFrame;
    uint32_t lastMode = 0;                    // what the last picture held (kMode*)
    uint32_t h264Mode = 0;                    // what the encoder was opened for
    int h264Profile = -1;                     // ... with this quality
    bool h264Half = false;                    // the top screen at 30 pictures a second
    uint32_t halfReceived = 0, halfLost = 0, halfKeyAsks = 0;
    int64_t halfWindowMs = 0, halfSinceMs = 0, fullSinceMs = 0, halfHoldMs = 10'000;
    int halfGoodWindows = 0;
    uint64_t h264SentEmu = 0;
    uint32_t h264KeySeq = 0;                  // the first packet of the last key frame
    int64_t h264BoostUntil = 0;               // more repair packets until then
    std::vector<uint8_t> yuvLutY;
    std::vector<int32_t> yuvLutU, yuvLutV;
    int32_t yuvLutK13 = 0, yuvLutK23 = 0;
    // the packets of a frame go out in their own thread (meanwhile the next one is made)
    void h264SendLoop();
    // H.264 packets sent again when the 3DS asks (LINK_VIDCAP_NACK), as in Azahar-Link: the
    // last ones that went out, with their bytes (written by the sender thread, read by the
    // input thread)
    static constexpr uint32_t kResendRing = 512;   // ~2 s of pictures (slot = seq % size)
    struct ResendSlot
    {
        bool valid = false;
        uint32_t seq = 0, frame = 0;
        int64_t sentMs = 0;      // when it first went out
        int64_t resentMs = 0;    // when it last went again (0: never)
        uint8_t resends = 0;
        uint16_t len = 0;
        std::array<uint8_t, LINK_FRAME_MAX_BYTES> bytes {};
    };
    std::mutex resendMutex;
    std::vector<ResendSlot> resendRing;      // (resendMutex) kResendRing slots once used
    int64_t resendWindowMs = 0;              // (resendMutex) the limit: packets per 100 ms
    uint32_t resendWindowN = 0;
    void keepForResend(const std::vector<uint8_t>& pk);   // sender thread, each packet sent
    /// input thread: picks the packets asked for that are still kept and not just sent again
    /// (copies into `out`) and notes them for processAcks. Sending is left to the caller,
    /// after the buttons of the same moment
    void pickResends(const LinkVideoNack& nk, std::vector<std::vector<uint8_t>>& out);
    void sendResends(const std::vector<std::vector<uint8_t>>& out);
    void probeStall(int64_t now);
    // seqs sent again: their receipt is waited for instead of counting them lost at once
    // (nackMutex, its own: the input thread notes them before the buttons of the same moment,
    // and must never wait for processAcks, which holds videoMutex a while)
    std::mutex nackMutex;
    static constexpr uint32_t kNackRing = 1024;
    std::array<uint32_t, kNackRing> nackedSeq {};
    std::array<int64_t, kNackRing> nackedMs {};
    std::atomic<bool> nack3ds { false };     // the 3DS asks for lost packets (LINK_VIDCAP_NACK)
    // statistics (10 s): requests, packets asked for, sent again, no longer kept (or too old),
    // held back by the limit; of those sent again confirmed / still lost
    std::atomic<uint32_t> statsNacks { 0 }, statsNackSeqs { 0 }, statsResent { 0 }, statsResentOld { 0 },
        statsResentLimited { 0 };
    // packets asked for that were not needed: confirmed already, or (the rest of a frame) sent
    // too recently for the 3DS to have missed them
    std::atomic<uint32_t> statsResentUnneeded { 0 };
    // the quickest receipt lately (ms, about the round trip; 0: none yet) - for the input thread
    std::atomic<int64_t> resendRttMs { 0 };
    uint64_t statsResentOk = 0, statsResentLost = 0;
    void stopH264Sender();
    std::unique_ptr<TilePool> tilePool;      // made by the video thread, ends with it
    bool timerPeriodSet = false;             // Windows: 1 ms timer while connected (pacing)
    std::thread h264SendThread;
    std::mutex h264SendMutex;
    std::condition_variable h264SendCv;
    std::vector<std::vector<uint8_t>> h264SendJob;
    bool h264SendHasJob = false, h264SendQuit = false;
    std::atomic<bool> h264SendAbort { false };
    uint8_t h264SendTo[16] = {};
    double h264SendPace = 3.0e6;
    int64_t h264SendEndUs = 0;

    // steady picture rate (tiles every tileDiv-th DS frame), see tilePace
    bool tileDivFits(int d) const;
    void tileSlower(bool net = false);
    bool tilesPending() const;
    void tilePace();
    void packTilePackets(std::vector<std::vector<uint8_t>>& packets,
                         std::vector<std::vector<uint16_t>>& packetTiles);
    int tileDiv = 2;
    double tileContentGap = 2;              // frames between the game's pictures, lately
    bool tileHeld = false;                  // a new picture waits for its turn
    uint64_t curEmuFrame = 0, tileLastEmu = 0, tileSentEmu = 0, tileSendEmu = 0, prevChangedEmu = 0;
    double tileFrameBytes = 0;              // bytes per picture lately
    int64_t tileRoomSince = 0;
    int64_t tileNetSlowMs = 0;              // last slowed down because the WiFi did not keep up
    uint32_t tileSameCount = 0;
    uint32_t tileLastMade = 0;
    double lz4Ratio = 0.65;
    int64_t tilesSentMs = 0;

    // receipts: delay of each packet until confirmed (spotting a queue in the WiFi)
    void noteAckDelay(int64_t delay, int64_t now);
    int64_t ackMinCur = 1000, ackMinPrev = 1000, ackMinSince = 0;
    double ackDelayRecent = 0;
    int64_t queueCutMs = 0;
    int32_t acksBehind = 0;
    double tilesRateActual = 0;
    int64_t tilesRateLastMs = 0;
    std::atomic<bool> queueSqueeze { false };
    uint64_t watchReceived = 0, watchLost = 0;

    // the 3DS's input packets: gaps mean the WiFi is too full (the picture makes room)
    int64_t lastInputMs = 0;
    std::atomic<int64_t> inputGapMax { 0 };
    std::atomic<uint32_t> inputGaps { 0 }, inputCount { 0 };
    uint32_t inputGapsSeen = 0, inputGapsLogged = 0;
    std::atomic<bool> inputSqueeze { false };

    // statistics for the log (every 10 s)
    void videoStats(int64_t now);
    bool statsReply(std::vector<uint8_t>& out);
    int64_t statsSince = 0;
    uint64_t statsFrames = 0, statsBytes = 0, statsReceived = 0, statsLost = 0;
    int64_t statsAckDelaySum = 0, statsAckDelayN = 0, statsAckDelayMax = 0, statsQueueCuts = 0;
    double statsSendMs = 0, statsSendMaxMs = 0, statsEncodeMs = 0;
    uint32_t statsSrcGaps[4] = {};
    size_t statsCmpRaw = 0, statsCmpLz4 = 0;

    std::atomic<uint64_t> lastWireBytes { 0 };
    std::mutex tuneMutex;
    LinkTuning defaultTuning = {};

    std::mutex reqMutex;   // serialises Request()
    std::mutex udpMutex;   // keeps udpSock alive for the video sender (not the requests)
    // closing / shutting down the control socket (never held while waiting for the 3DS):
    // Disconnect wakes a request that waits without taking reqMutex
    std::mutex sockMutex;
    std::atomic<intptr_t> tcpSock { -1 };
    // the connection is over (the 3DS closed or lost, or Disconnect): a request waiting for the
    // 3DS gives up within 100 ms - shutdown alone does not wake a wait on Windows, and the play
    // time exchange waited out its 30 s timeout before knocking could start
    std::atomic<bool> connAbort { false };
    intptr_t udpSock = -1;
    uint32_t seq = 1;
    // last member: destroyed first, while the mutexes its request uses still exist
    std::future<std::vector<uint8_t>> statsFuture;
};

Client& Get();

// work that must not hold up the caller (a request to the 3DS from the UI or the emulator
// thread): its own thread, counted, so the end of melonDS can wait for it (WaitBackground)
// instead of tearing down what it still uses
void Background(std::function<void()> fn);
// waits until no Background work runs (at most maxMs); false: some still runs
bool WaitBackground(int maxMs);

}

#endif
