// Skywave process entry: CLI, wiring, headless loop (ARCHITECTURE.md).
#include <utility>
#include <algorithm>
#include <chrono>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#else
#include <unistd.h>
#endif

#include <csignal>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "core/config.hpp"
#include "core/constants.hpp"
#include "tcp/executor.hpp"
#include "core/log.hpp"
#include "io/audio.hpp"
#include "tcp/server.hpp"
#include "worker.hpp"
#ifdef SKW_HAVE_VOICE
#include "voice/session.hpp"
#endif
#ifdef SKW_HAVE_GUI
#include "gui/gui.hpp"
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;
volatile std::sig_atomic_t g_unkeyed = 0;  // PTT released on the way out
// The first signal asks for a clean exit. If that hangs (a sound driver
// that never returns), the next one ends the process - once the rig has
// been released, or at the third in any case.
void onSignal(int) {
  if (g_stop && (g_unkeyed || g_stop > 1)) _exit(1);
  g_stop = g_stop + 1;
}

#ifdef _WIN32
volatile std::sig_atomic_t g_done = 0;  // main() is returning
// Ctrl-C and Ctrl-Break act like the signals above. Windows ends the
// process when this returns from a closed console, a logoff or a shutdown
// (or after five seconds): hold it until the rig is released and the
// settings are saved.
BOOL WINAPI onConsole(DWORD event) {
  onSignal(0);
  if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT) return TRUE;
  for (int i = 0; i < 480 && !g_done; ++i) Sleep(10);
  return TRUE;
}
#endif

void printHelp() {
  std::printf(
      "skywave %s - HF software audio modem\n"
      "\n"
      "  --gui                    launch GUI (requires GUI build)\n"
      "  --callsign <CALL>        local callsign\n"
      "  --config <path>          INI load/save path\n"
      "  --family <name>          wide|mid|narrow|ultra\n"
      "  --data-port <n>          TCP data port (default %u)\n"
      "  --ctrl-port <n>          TCP control port (default %u)\n"
      "  --voice-port <n>         TCP voice port (default %u)\n"
      "  --audio-in <index|name>  PortAudio input device (name preferred)\n"
      "  --audio-out <index|name> PortAudio output device (name preferred)\n"
      "  --list-audio             list audio devices and exit\n"
      "  --replay <wav>           feed RX from WAV file (test mode)\n"
      "  --record <wav>           record TX audio to WAV (with --replay)\n"
      "  --log-level <0-4>        0=TRACE .. 4=ERROR\n"
      "  --log-file <path>        log to file\n"
      "  --version                print version\n"
      "  --help                   this text\n",
      SKW_VERSION, skw::kPortData, skw::kPortCtrl, skw::kPortVoice);
}

struct CliArgs {
  std::string configPath;
  std::string replayPath;
  std::string recordPath;
  bool listAudio = false;
  bool showHelp = false;
  bool showVersion = false;
  bool parseOk = true;
};

CliArgs parseCli(int argc, char** argv, skw::Config& cfg) {
  CliArgs a;
  auto need = [&](int& i, const char* opt) -> const char* {
    if (i + 1 >= argc) {
      std::fprintf(stderr, "missing argument for %s\n", opt);
      a.parseOk = false;
      return nullptr;
    }
    return argv[++i];
  };
  auto port = [&](int& i, const char* opt, uint16_t& out) {
    const char* v = need(i, opt);
    if (v && !skw::parsePort(v, out)) {
      std::fprintf(stderr, "bad port for %s: %s\n", opt, v);
      a.parseOk = false;
    }
  };
  for (int i = 1; i < argc; ++i) {
    const char* s = argv[i];
    if (!std::strcmp(s, "--help")) a.showHelp = true;
    else if (!std::strcmp(s, "--version")) a.showVersion = true;
    else if (!std::strcmp(s, "--list-audio")) a.listAudio = true;
    else if (!std::strcmp(s, "--gui")) cfg.guiEnabled = true;
    // Same rule as the INI key: invalid -> placeholder (TX blocked) + WARN.
    else if (!std::strcmp(s, "--callsign")) { if (auto* v = need(i, s)) cfg.applyEntry("station.callsign", v); }
    else if (!std::strcmp(s, "--config")) { if (auto* v = need(i, s)) a.configPath = v; }
    else if (!std::strcmp(s, "--replay")) { if (auto* v = need(i, s)) a.replayPath = v; }
    else if (!std::strcmp(s, "--record")) { if (auto* v = need(i, s)) a.recordPath = v; }
    else if (!std::strcmp(s, "--family")) {
      if (auto* v = need(i, s)) {
        if (auto f = skw::familyFromString(v)) cfg.family = *f;
        else { std::fprintf(stderr, "bad family: %s\n", v); a.parseOk = false; }
      }
    }
    else if (!std::strcmp(s, "--data-port")) port(i, s, cfg.dataPort);
    else if (!std::strcmp(s, "--ctrl-port")) port(i, s, cfg.ctrlPort);
    else if (!std::strcmp(s, "--voice-port")) port(i, s, cfg.voicePort);
    else if (!std::strcmp(s, "--audio-in")) { if (auto* v = need(i, s)) skw::parseAudioDevice(v, cfg.inputDevice, cfg.inputDeviceName); }
    else if (!std::strcmp(s, "--audio-out")) { if (auto* v = need(i, s)) skw::parseAudioDevice(v, cfg.outputDevice, cfg.outputDeviceName); }
    else if (!std::strcmp(s, "--log-level")) { 
      if (auto* v = need(i, s); v && !skw::parseInteger(v, cfg.logLevel)) {
        std::fprintf(stderr, "bad log level: %s\n", v);
        a.parseOk = false;
      }
    }
    else if (!std::strcmp(s, "--log-file")) { if (auto* v = need(i, s)) cfg.logFile = v; }
    else {
      std::fprintf(stderr, "unknown option: %s\n", s);
      a.parseOk = false;
    }
  }
  return a;
}

#ifdef SKW_HAVE_GUI
// Index to show as selected: a configured name, resolved now. A name with
// no device is kMissingDevice, not -1: that is the system default. A
// configured INDEX is good only for the first open (devices are renumbered
// as they come and go); from then on it means the device it opened.
int selectedDevice(const std::string& name, int index,
                   const std::string& openName, bool input) {
  const std::string& want = name.empty() && index >= 0 ? openName : name;
  if (want.empty()) return index;
  const int found = skw::findAudioDevice(want, input);
  return found < 0 ? skw::Gui::kMissingDevice : found;
}
#endif  // SKW_HAVE_GUI

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  // Sleeps are otherwise rounded up to 16 ms, keying and audio with them.
  timeBeginPeriod(1);
#else
  // A dead `| tee log` must not end the modem at its next log line, keyed.
  std::signal(SIGPIPE, SIG_IGN);
#endif
  skw::Config cfg;
  // The configuration exactly as LOADED from the INI (before CLI
  // overrides): the base of the exit-time three-way merge.
  skw::Config loadedCfg;
  // Two-pass CLI so --config loads first, then CLI overrides win
  // (CONFIGURATION.md precedence).
  CliArgs pre = parseCli(argc, argv, cfg);
  if (!pre.parseOk) return 2;
  if (pre.showHelp) { printHelp(); return 0; }
  if (pre.showVersion) { std::printf("skywave %s\n", SKW_VERSION); return 0; }
  // File mode is driven by the replay: without one there is no input, no
  // control port and nothing to transmit, so a recording would be empty.
  if (!pre.recordPath.empty() && pre.replayPath.empty()) {
    std::fprintf(stderr, "--record needs --replay (file mode records the "
                         "TX produced while replaying a WAV)\n");
    return 2;
  }
  if (!pre.configPath.empty()) {
    cfg = skw::Config{};
    if (!cfg.load(pre.configPath)) {
      SKW_WARN("config: cannot read %s (starting from defaults)",
               pre.configPath.c_str());
    }
    loadedCfg = cfg;
    parseCli(argc, argv, cfg);  // overrides
  }

  skw::log::setLevel(skw::LogLevel(cfg.logLevel));
  if (!cfg.logFile.empty()) skw::log::setFile(cfg.logFile);

  if (pre.listAudio) {
    auto devices = skw::listAudioDevices();
    std::printf("index  in  out  name\n");
    for (const auto& d : devices) {
      std::printf("%5d %3d %4d  %s%s%s\n", d.index, d.maxInputChannels,
                  d.maxOutputChannels, d.name.c_str(),
                  d.defaultInput ? " [default in]" : "",
                  d.defaultOutput ? " [default out]" : "");
    }
    return 0;
  }

  SKW_INFO("skywave %s starting (family=%s, band=%s)", SKW_VERSION,
           skw::toString(cfg.family).c_str(), skw::toString(cfg.band).c_str());
  if (cfg.family == skw::Family::Ultra && !cfg.ultraEnable) {
    SKW_ERROR("family ULTRA requires modem.ultra_enable=true");
    return 2;
  }

  // Band profile before anything band-dependent is built (the worker
  // re-selects it too, and rebuilds its own converters).
  skw::setActiveBand(cfg.band);
  // RX ring: 8 s (as the ST2 world uses). At 1 s, one long-window decode
  // under load overran it and the audio callback dropped samples silently.
  // TX ring: 1 s; the worker stages each burst and feeds it as it drains.
  skw::SampleRing rxRing(skw::kFsAudio * 8);
  // GUI copy of the input (waterfall, level meter): written by the audio
  // callback alongside rxRing, read by the GUI on the main thread.
  skw::SampleRing guiTap(skw::kFsAudio * 2);
  skw::SampleRing* const guiTapPtr = cfg.guiEnabled ? &guiTap : nullptr;
  skw::SampleRing txRing(skw::kFsAudio);

  const bool fileMode = !pre.replayPath.empty() || !pre.recordPath.empty();
  skw::AudioConfig startAudio;
  startAudio.inputDevice = cfg.inputDevice;
  startAudio.outputDevice = cfg.outputDevice;
  startAudio.inputName = cfg.inputDeviceName;
  startAudio.outputName = cfg.outputDeviceName;
  startAudio.inputGainDb = cfg.inputGainDb;
  startAudio.rxTap = guiTapPtr;
  auto audio = fileMode
                   ? skw::makeFileBackend(pre.replayPath, pre.recordPath,
                                          rxRing, txRing)
                   : skw::makeDeviceBackend(startAudio, rxRing, txRing);
  if (!audio->start()) return 1;

  skw::SteadyClock clock;
  // A replay has no radio behind it: a recording that contains a call to
  // this station must not key the real one.
  skw::Config workerCfg = cfg;
  if (fileMode) workerCfg.pttMethod = skw::PttMethod::None;
  skw::ModemWorker worker(workerCfg, clock, rxRing, txRing);
  worker.setOutputLatencySec(audio->outputLatencySec());

#ifdef _WIN32
  SetConsoleCtrlHandler(onConsole, TRUE);
#else
  std::signal(SIGINT, onSignal);
  std::signal(SIGTERM, onSignal);
  // Terminal closed / SSH session gone: a clean exit like the others, or
  // the rig is left to whatever the serial driver does with a dead process.
  // (Under nohup it is ignored, and stays so.)
  if (std::signal(SIGHUP, onSignal) == SIG_IGN) std::signal(SIGHUP, SIG_IGN);
  std::signal(SIGQUIT, onSignal);
#endif

  if (fileMode) {
    // File mode runs the worker inline, faster than real time, until the
    // replay is exhausted and the pipeline is drained.
    while (!g_stop) {
      bool srcDone = audio->finished();
      size_t processed = worker.runOnce();
      if (srcDone && processed == 0) break;
    }
    audio->finished();  // final TX drain
  } else {
    // TCP surface (INTERFACES.md): data, control and (voice builds) voice
    // ports polled from this thread; the worker owns the modem and is
    // bridged through its thread-safe queues.
    skw::TcpServer dataSrv, ctrlSrv, voiceSrv;
    if (!dataSrv.open(cfg.dataPort) || !ctrlSrv.open(cfg.ctrlPort)) {
      SKW_ERROR("cannot bind TCP ports %u/%u", cfg.dataPort, cfg.ctrlPort);
      audio->stop();
      return 1;
    }
#ifdef SKW_HAVE_VOICE
    if (!voiceSrv.open(cfg.voicePort)) {
      SKW_WARN("cannot bind voice port %u (voice media unavailable)",
               cfg.voicePort);
    }
    skw::VoiceRecordParser voiceParse;
    uint32_t voiceBadSeen = 0;  // malformed uplink records already logged
    uint32_t voiceTxSeq = 0;
    uint64_t voiceSamples = 0;
    uint32_t voiceGen = voiceSrv.clientGeneration();
#endif
    SKW_INFO("tcp: data=%u control=%u", dataSrv.boundPort(),
             ctrlSrv.boundPort());
    skw::LineBuffer ctrlLines;
    uint32_t ctrlGen = ctrlSrv.clientGeneration();
    skw::ControlExecutor ctrlExec(
        [&worker](const std::string& l) { return worker.control(l); });
    // Data-port intake stops while the modem's own TX backlog (coalesce
    // window + sealed messages) is this deep: unread bytes then stay in
    // the kernel socket buffer and TCP flow control pushes back on the
    // client. Several minutes of air time even at the fastest modes, so
    // normal transfers never notice.
    constexpr size_t kDataInBacklogCap = 4u << 20;  // 4 MiB
    // Delivered payload waiting for a data client. Bounded: an unattended
    // modem receiving a large file must not grow this without limit, and
    // stale payload is worthless to a client that attaches later anyway,
    // so the OLDEST bytes are dropped once the cap is passed.
    constexpr size_t kDataHoldCap = 1u << 20;  // 1 MiB
    std::vector<uint8_t> dataOut;
    bool dataHoldWarned = false;
    worker.start();
#ifdef SKW_HAVE_GUI
    // GUI runs on THIS (main) thread - SDL requires it - while the worker
    // keeps its own thread. A failed window falls back to headless.
    std::optional<skw::Gui> gui;
    if (cfg.guiEnabled) {
      gui.emplace(worker);
      gui->setAudioTap(guiTapPtr);
      if (!gui->init(cfg.guiWidth, cfg.guiHeight)) {
        SKW_WARN("gui: no window available; continuing headless");
        gui.reset();
      } else {
        gui->setAudioSelection(
            selectedDevice(cfg.inputDeviceName, cfg.inputDevice,
                           audio->inputName(), true),
            selectedDevice(cfg.outputDeviceName, cfg.outputDevice,
                           audio->outputName(), false));
        gui->setPortInfo(cfg.dataPort, cfg.ctrlPort, cfg.voicePort);
      }
    }
#endif
    // Sound-device loss (USB codec unplugged, driver stalled). The worker
    // releases PTT at once; here the SAME devices are reopened by name as
    // soon as they are back - never the system default, which is the
    // speakers.
    using Clk = std::chrono::steady_clock;
    skw::AudioConfig audioCfg = audio->reopenConfig();
    bool audioDown = false;
    Clk::time_point audioRetryAt{};
    int audioRetrySec = 2;
    auto audioLost = [&] {
      audioDown = true;
      worker.setAudioLost(true);
      audioRetrySec = 2;
      audioRetryAt = Clk::now() + std::chrono::seconds(audioRetrySec);
    };
    // (Re)open the stream; PortAudio rebuilds its device list on the way.
    auto openAudio = [&](const skw::AudioConfig& want) {
      worker.setAudioLost(true);  // nothing is keyed into the gap
      audio->stop();
      audio = skw::makeDeviceBackend(want, rxRing, txRing);
      if (!audio->start()) return false;
      audioCfg = audio->reopenConfig();
      worker.setOutputLatencySec(audio->outputLatencySec());
      audioDown = false;
      worker.setAudioLost(false);
      return true;
    };
#ifdef SKW_HAVE_GUI
    auto showDevices = [&] {
      if (!gui) return;
      gui->setAudioDevices(skw::listAudioDevices());
      gui->setAudioSelection(
          selectedDevice(cfg.inputDeviceName, cfg.inputDevice,
                         audioCfg.inputName, true),
          selectedDevice(cfg.outputDeviceName, cfg.outputDevice,
                         audioCfg.outputName, false));
    };
#endif
    while (!g_stop) {
      if (!audioDown && !audio->alive()) {
        SKW_ERROR("audio: stream stopped (in '%s' out '%s'); waiting for it "
                  "to come back", audioCfg.inputName.c_str(),
                  audioCfg.outputName.c_str());
        audioLost();
      } else if (audioDown && Clk::now() >= audioRetryAt) {
        if (openAudio(audioCfg)) {
          SKW_INFO("audio: stream restored");
#ifdef SKW_HAVE_GUI
          showDevices();
#endif
        } else {
          audioRetrySec = std::min(audioRetrySec * 2, 30);
          audioRetryAt = Clk::now() + std::chrono::seconds(audioRetrySec);
        }
      }
      // Data port: client bytes -> engine; delivered bytes -> client.
      const size_t backlog = worker.txBufferBytes();
      const size_t room =
          backlog >= kDataInBacklogCap ? 0 : kDataInBacklogCap - backlog;
      auto inBytes =
          dataSrv.poll(std::min(room, skw::TcpServer::kDefaultReadCap));
      if (!inBytes.empty()) worker.submitAppData(inBytes);
      auto outBytes = worker.takeAppData();
      dataOut.insert(dataOut.end(), outBytes.begin(), outBytes.end());
      if (!dataOut.empty() && dataSrv.clientConnected()) {
        dataSrv.send(dataOut);
        dataOut.clear();
        dataHoldWarned = false;
      } else if (dataOut.size() > kDataHoldCap) {
        const size_t drop = dataOut.size() - kDataHoldCap;
        dataOut.erase(dataOut.begin(), dataOut.begin() + long(drop));
        if (!dataHoldWarned) {
          dataHoldWarned = true;
          SKW_WARN("data port: no client attached; discarding delivered "
                   "payload beyond %zu bytes", kDataHoldCap);
        }
      }
      for (auto& rec : worker.takeMonitorRecords()) {
        if (dataSrv.clientConnected()) dataSrv.send(rec);
      }
#ifdef SKW_HAVE_VOICE
      // Voice port: uplink PCM records -> encoder; decoded downlink PCM
      // back out as records (INTERFACES.md; media is PCM only).
      {
        auto vin = voiceSrv.poll();
        if (voiceSrv.clientGeneration() != voiceGen) {
          voiceGen = voiceSrv.clientGeneration();
          voiceParse.reset();  // a new client starts on a record boundary
        }
        voiceParse.feed(vin);
        if (voiceParse.badRecords() != voiceBadSeen) {
          SKW_WARN("voice port: %u malformed record(s) discarded",
                   unsigned(voiceParse.badRecords() - voiceBadSeen));
          voiceBadSeen = voiceParse.badRecords();
        }
      }
      for (auto& rec : voiceParse.take()) {
        if (rec.type == skw::kVoiceRecUplink) worker.submitVoicePcm(rec.pcm);
      }
      if (voiceSrv.clientConnected()) {
        auto pcm = worker.takeVoicePcm(800);  // 100 ms
        if (!pcm.empty()) {
          skw::VoiceRecord out;
          out.type = skw::kVoiceRecDownlink;
          out.sequence = voiceTxSeq++;
          out.sampleCounter = voiceSamples;
          voiceSamples += pcm.size();
          out.pcm = std::move(pcm);
          voiceSrv.send(out.pack());
        }
      }
#endif
      // Control port: lines -> dispatcher; EVT:/MON: notifications out.
      // A dropped client's unterminated line ("CONNECT W1A") must not
      // prefix the next client's first command.
      auto ctrlIn = ctrlSrv.poll();
      if (ctrlSrv.clientGeneration() != ctrlGen) {
        ctrlGen = ctrlSrv.clientGeneration();
        ctrlLines.reset();
      }
      ctrlLines.feed(ctrlIn);
      // Commands run on the executor's thread (it may wait out a decode);
      // answers go back in order, and only to the client that asked.
      for (auto& line : ctrlLines.takeLines()) ctrlExec.post(line, ctrlGen);
      for (auto& r : ctrlExec.takeResults()) {
        if (r.tag == ctrlGen && ctrlSrv.clientConnected()) {
          ctrlSrv.send(r.response + "\n");
        }
      }
      for (auto& note : worker.takeNotifications()) {
        if (ctrlSrv.clientConnected()) ctrlSrv.send(note + "\n");
      }
#ifdef SKW_HAVE_GUI
      if (gui) {
        if (!gui->frame()) break;  // window closed
        // Audio device change from the Settings panel. The stream is
        // owned HERE, so the swap happens between frames: stop, reopen
        // on the requested devices, fall back to the old pair if the
        // new one refuses to start. The worker keeps running - the
        // rings just pause while the stream is down.
        if (auto req = gui->takeAudioRequest()) {
          // (Not .ptt: a release that keeps failing holds that on, and the
          // unplugged radio behind it is what Rescan is for.)
          if (worker.telemetry().txActive) {
            gui->noteAudio("FAILED: transmitting - try again when it ends");
          } else if (req->rescan) {
            // PortAudio only looks for devices when it starts, so a new
            // list means reopening the stream.
            const bool ok = openAudio(audioCfg);
            if (!ok) audioLost();
            showDevices();
            gui->noteAudio(ok ? "OK: device list refreshed"
                              : "FAILED: the devices in use are gone "
                                "or no longer unique - audio is DOWN, "
                                "choose them again");
          } else {
            const skw::AudioConfig before = audioCfg;
            skw::AudioConfig want;
            want.inputDevice = req->inDev;
            want.outputDevice = req->outDev;
            want.inputName = req->inName;
            want.outputName = req->outName;
            want.inputGainDb = cfg.inputGainDb;
            want.rxTap = guiTapPtr;
            if (openAudio(want)) {
              // Persists via --config save, BY NAME: the index is only
              // valid until the next device comes or goes. "System
              // default" stays a choice of its own.
              cfg.inputDevice = req->inDev;
              cfg.outputDevice = req->outDev;
              cfg.inputDeviceName = req->inName;
              cfg.outputDeviceName = req->outName;
              gui->noteAudio("OK: stream running on in='" +
                             audio->inputName() + "' out='" +
                             audio->outputName() + "'");
            } else {
              SKW_WARN("gui: audio device change failed; reverting");
              const bool back = openAudio(before);
              if (!back) audioLost();
              gui->noteAudio(back ? "FAILED: kept previous devices"
                                  : "FAILED: previous devices also refused "
                                    "- audio is DOWN");
            }
            showDevices();
          }
        }
        continue;                  // vsync paces the loop
      }
#endif
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
#ifdef SKW_HAVE_GUI
    if (gui) gui->shutdown();
#endif
    worker.stop();
  }
  g_unkeyed = 1;

  auto t = worker.telemetry();
  SKW_INFO("shutdown: rx=%llu tx=%llu samples, rx overrun=%llu samples",
           (unsigned long long)t.rxSamplesTotal,
           (unsigned long long)t.txSamplesTotal,
           (unsigned long long)rxRing.dropped());
  SKW_INFO("shutdown: rx decode %llu attempts, %.1f s total, mean %.1f ms, "
           "max %.1f ms",
           (unsigned long long)t.rxDecodeCalls, double(t.rxDecodeUsTotal) * 1e-6,
           t.rxDecodeCalls ? double(t.rxDecodeUsTotal) / double(t.rxDecodeCalls) * 1e-3
                           : 0.0,
           double(t.rxDecodeUsMax) * 1e-3);
  SKW_INFO("shutdown: rx captures %llu opened, %llu dropped by the backlog cap",
           (unsigned long long)t.rxCapturesOpened,
           (unsigned long long)t.rxCapturesDropped);

  // Save what the modem is running NOW: the worker's copy carries every
  // control-port change (MYCALL, FAMILY, PTT*, ENCRYPTKEY...), while
  // main's `cfg` is the startup snapshot plus the audio devices that only
  // main manages. Saving the startup copy threw away all runtime changes.
  // Merged, not overwritten: a key the operator edited in the file while
  // we ran survives unless it was also changed at runtime (runtime wins,
  // WARN logged). CLI overrides differ from the loaded base, so they
  // persist exactly as before.
  if (!pre.configPath.empty()) {
    skw::Config out = worker.config();
    if (fileMode) out.pttMethod = cfg.pttMethod;
    out.inputDevice = cfg.inputDevice;
    out.outputDevice = cfg.outputDevice;
    out.inputDeviceName = cfg.inputDeviceName;
    out.outputDeviceName = cfg.outputDeviceName;
    if (!out.saveMerged(pre.configPath, loadedCfg)) {
      SKW_WARN("config: cannot write %s", pre.configPath.c_str());
    }
  }
  // Last: closing a sound device that is gone can hang.
#ifdef _WIN32
  g_done = 1;
#endif
  audio->stop();
  return 0;
}
