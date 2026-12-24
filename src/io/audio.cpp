#include "io/audio.hpp"

#include <algorithm>
#include <memory>
#include <utility>
#include <portaudio.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

#include "core/constants.hpp"
#include "core/log.hpp"
#include "io/wav.hpp"

namespace skw {
namespace {

constexpr unsigned kFramesPerBuffer = 256;  // ~5.3 ms at 48 kHz

float dbToLinear(double db) { return float(std::pow(10.0, db / 20.0)); }

// ------------------------------------------------------------- device backend
class DeviceBackend final : public AudioBackend {
 public:
  DeviceBackend(const AudioConfig& cfg, SampleRing& rx, SampleRing& tx)
      : cfg_(cfg), rx_(rx), tx_(tx), tap_(cfg.rxTap),
        inGain_(dbToLinear(cfg.inputGainDb)) {}

  ~DeviceBackend() override { stop(); }

  double outputLatencySec() const override { return outLatencySec_; }

  bool start() override {
    PaError err = Pa_Initialize();
    if (err != paNoError) {
      SKW_ERROR("portaudio init: %s", Pa_GetErrorText(err));
      return false;
    }
    paUp_ = true;

    PaStreamParameters inP{}, outP{};
    inP.device = cfg_.inputDevice >= 0 ? cfg_.inputDevice
                                       : Pa_GetDefaultInputDevice();
    outP.device = cfg_.outputDevice >= 0 ? cfg_.outputDevice
                                         : Pa_GetDefaultOutputDevice();
    // By name: resolved NOW, because indices shift as devices come and go.
    // A missing named device is an error, never a silent fallback - the
    // default output is the speakers, not the radio.
    if (!cfg_.inputName.empty()) {
      inP.device = cfg_.exactNames && cfg_.inputCount > 0
                       ? sameDevice(cfg_.inputName, cfg_.inputCount,
                                    cfg_.inputNth, true)
                       : resolveNamed(cfg_.inputDevice, cfg_.inputName, true);
      if (inP.device < 0) {
        SKW_ERROR("audio: input device '%s' not found",
                  cfg_.inputName.c_str());
        return false;
      }
    }
    if (!cfg_.outputName.empty()) {
      outP.device =
          cfg_.exactNames && cfg_.outputCount > 0
              ? sameDevice(cfg_.outputName, cfg_.outputCount, cfg_.outputNth,
                           false)
              : resolveNamed(cfg_.outputDevice, cfg_.outputName, false);
      if (outP.device < 0) {
        SKW_ERROR("audio: output device '%s' not found",
                  cfg_.outputName.c_str());
        return false;
      }
    }
    if (inP.device == paNoDevice || outP.device == paNoDevice) {
      SKW_ERROR("portaudio: no input/output device");
      return false;
    }
    // A stored INDEX goes stale when devices come and go (the GUI and
    // CLI still accept indices): range-check it, and never dereference
    // the NULL Pa_GetDeviceInfo returns for an index that is gone.
    const int count = Pa_GetDeviceCount();
    const PaDeviceInfo* inInfo =
        inP.device >= 0 && inP.device < count ? Pa_GetDeviceInfo(inP.device)
                                              : nullptr;
    const PaDeviceInfo* outInfo =
        outP.device >= 0 && outP.device < count
            ? Pa_GetDeviceInfo(outP.device)
            : nullptr;
    if (!inInfo || !outInfo) {
      SKW_ERROR("audio: device index %d/%d does not exist (%d devices)",
                inP.device, outP.device, count);
      return false;
    }
    inP.channelCount = 1;
    inP.sampleFormat = paFloat32;
    inP.suggestedLatency = inInfo->defaultLowInputLatency;
    outP.channelCount = 1;
    outP.sampleFormat = paFloat32;
    outP.suggestedLatency = outInfo->defaultLowOutputLatency;

    err = Pa_OpenStream(&stream_, &inP, &outP, kFsAudio, kFramesPerBuffer,
                        paNoFlag, &DeviceBackend::paCallback, this);
    if (err != paNoError) {
      SKW_ERROR("portaudio open: %s", Pa_GetErrorText(err));
      return false;
    }
    err = Pa_StartStream(stream_);
    if (err != paNoError) {
      SKW_ERROR("portaudio start: %s", Pa_GetErrorText(err));
      return false;
    }
    inName_ = inInfo->name ? inInfo->name : "";
    outName_ = outInfo->name ? outInfo->name : "";
    reopen_ = cfg_;
    reopen_.exactNames = true;
    reopen_.inputDevice = inP.device;
    reopen_.outputDevice = outP.device;
    reopen_.inputName = inName_;
    reopen_.outputName = outName_;
    countSame(inP.device, inName_, true, reopen_.inputCount, reopen_.inputNth);
    countSame(outP.device, outName_, false, reopen_.outputCount,
              reopen_.outputNth);
    beatsSeen_ = beats_.load(std::memory_order_relaxed);
    // Running means calling back. Some devices take a few seconds to start:
    // until then a burst would only key a dead carrier.
    const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (beats_.load(std::memory_order_relaxed) == beatsSeen_) {
      if (std::chrono::steady_clock::now() > giveUp) {
        SKW_ERROR("audio: '%s' / '%s' opened but delivers no audio",
                  inName_.c_str(), outName_.c_str());
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    beatAt_ = std::chrono::steady_clock::now();
    if (const PaStreamInfo* si = Pa_GetStreamInfo(stream_)) {
      outLatencySec_ = si->outputLatency;
    }
    SKW_INFO("audio: duplex stream running (in=%d '%s' out=%d '%s', %d Hz, "
             "output latency %.1f ms)",
             inP.device, inInfo->name ? inInfo->name : "?", outP.device,
             outInfo->name ? outInfo->name : "?", kFsAudio,
             outLatencySec_ * 1e3);
    return true;
  }

  void stop() override {
    if (stream_) {
      // Pa_StopStream waits for the queued buffers to play, which a device
      // that is gone never does.
      if (alive()) Pa_StopStream(stream_);
      else Pa_AbortStream(stream_);
      Pa_CloseStream(stream_);
      stream_ = nullptr;
    }
    if (paUp_) {
      Pa_Terminate();
      paUp_ = false;
    }
  }

  bool finished() override { return false; }

  // An unplugged device does not reliably end the stream: some drivers
  // report it active for ever and just stop calling back. So the callback
  // count must move as well.
  bool alive() override {
    if (!stream_ || Pa_IsStreamActive(stream_) != 1) return false;
    const auto now = std::chrono::steady_clock::now();
    const uint32_t beats = beats_.load(std::memory_order_relaxed);
    if (beats != beatsSeen_) {
      beatsSeen_ = beats;
      beatAt_ = now;
    }
    return now - beatAt_ < std::chrono::milliseconds(kDeadAfterMs);
  }
  std::string inputName() const override { return inName_; }
  std::string outputName() const override { return outName_; }
  AudioConfig reopenConfig() const override { return reopen_; }

 private:
  static constexpr int kDeadAfterMs = 1500;

  static std::vector<int> usable(bool input, std::vector<std::string>& names) {
    std::vector<int> idx;
    for (int i = 0; i < Pa_GetDeviceCount(); ++i) {
      const PaDeviceInfo* d = Pa_GetDeviceInfo(i);
      if (!d || (input ? d->maxInputChannels : d->maxOutputChannels) <= 0) continue;
      idx.push_back(i);
      names.push_back(d->name ? d->name : "");
    }
    return idx;
  }
  static int sameDevice(const std::string& name, int count, int nth,
                        bool input) {
    std::vector<std::string> names;
    const auto idx = usable(input, names);
    const int at = pickSameDevice(names, name, count, nth);
    return at < 0 ? -1 : idx[size_t(at)];
  }
  static void countSame(int device, const std::string& name, bool input,
                        int& count, int& nth) {
    std::vector<std::string> names;
    const auto idx = usable(input, names);
    count = nth = 0;
    for (size_t i = 0; i < idx.size(); ++i) {
      if (names[i] != name) continue;
      if (idx[i] == device) nth = count;
      ++count;
    }
  }
  static int resolveNamed(int index, const std::string& name, bool input) {
    if (index >= 0 && index < Pa_GetDeviceCount()) {
      const PaDeviceInfo* d = Pa_GetDeviceInfo(index);
      if (d && d->name && name == d->name &&
          (input ? d->maxInputChannels : d->maxOutputChannels) > 0) {
        return index;
      }
    }
    return findAudioDevice(name, input);
  }

  // Hard real-time context: no allocation, no locks, no logging.
  static int paCallback(const void* input, void* output, unsigned long frames,
                        const PaStreamCallbackTimeInfo*,
                        PaStreamCallbackFlags, void* user) {
    auto* self = static_cast<DeviceBackend*>(user);
    const float* in = static_cast<const float*>(input);
    float* out = static_cast<float*>(output);
    self->beats_.fetch_add(1, std::memory_order_relaxed);

    if (in) {
      float scaled[kFramesPerBuffer];
      unsigned n = frames < kFramesPerBuffer ? unsigned(frames)
                                             : kFramesPerBuffer;
      for (unsigned i = 0; i < n; ++i) scaled[i] = in[i] * self->inGain_;
      self->rx_.write({scaled, n});
      if (self->tap_) self->tap_->write({scaled, n});
    }
    if (out) {
      // output_gain_db is applied once, by the worker when it stages the
      // burst (it used to be applied here as well: -5 dB gave -10 dB).
      size_t got = self->tx_.read({out, size_t(frames)});
      // Ring underrun -> silence, never garbage.
      std::memset(out + got, 0, (frames - got) * sizeof(float));
    }
    return paContinue;
  }

  AudioConfig cfg_;
  SampleRing& rx_;
  SampleRing& tx_;
  SampleRing* tap_ = nullptr;  // GUI copy of the input (may be null)
  float inGain_;
  double outLatencySec_ = 0.0;
  PaStream* stream_ = nullptr;
  bool paUp_ = false;
  std::string inName_, outName_;
  AudioConfig reopen_;
  std::atomic<uint32_t> beats_{0};  // callbacks run
  uint32_t beatsSeen_ = 0;          // alive()'s last look at beats_
  std::chrono::steady_clock::time_point beatAt_{};
};

// --------------------------------------------------------------- file backend
class FileBackend final : public AudioBackend {
 public:
  FileBackend(std::string replayPath, std::string recordPath, SampleRing& rx,
              SampleRing& tx)
      : replayPath_(std::move(replayPath)), recordPath_(std::move(recordPath)),
        rx_(rx), tx_(tx) {}

  bool start() override {
    {
      WavData wav;
      if (!wavRead(replayPath_, wav)) {
        SKW_ERROR("replay: cannot read %s", replayPath_.c_str());
        return false;
      }
      if (wav.sampleRate != kFsAudio) {
        SKW_ERROR("replay: %s is %d Hz, need %d Hz", replayPath_.c_str(),
                  wav.sampleRate, kFsAudio);
        return false;
      }
      source_ = std::move(wav.samples);
      SKW_INFO("replay: %zu samples (%.2f s) from %s", source_.size(),
               double(source_.size()) / kFsAudio, replayPath_.c_str());
    }
    return true;
  }

  void stop() override {
    if (!recordPath_.empty()) {
      if (wavWrite(recordPath_, recorded_.data(), recorded_.size(), kFsAudio)) {
        SKW_INFO("record: wrote %zu samples (%.2f s) to %s", recorded_.size(),
                 double(recorded_.size()) / kFsAudio, recordPath_.c_str());
      } else {
        SKW_ERROR("record: cannot write %s", recordPath_.c_str());
      }
    }
  }

  // Called from the main loop: push a chunk of replay into rxRing and drain
  // txRing into the record buffer. Runs faster than real time.
  bool finished() override {
    if (srcPos_ < source_.size()) {
      size_t chunk = std::min<size_t>(kFramesPerBuffer,
                                      source_.size() - srcPos_);
      size_t pushed = rx_.write({source_.data() + srcPos_, chunk});
      srcPos_ += pushed;
    }
    float buf[1024];
    size_t got;
    while ((got = tx_.read({buf, sizeof(buf) / sizeof(buf[0])})) > 0) {
      recorded_.insert(recorded_.end(), buf, buf + got);
    }
    return srcPos_ >= source_.size() && rx_.readAvailable() == 0;
  }

 private:
  std::string replayPath_;
  std::string recordPath_;
  SampleRing& rx_;
  SampleRing& tx_;
  std::vector<float> source_;
  size_t srcPos_ = 0;
  std::vector<float> recorded_;
};

}  // namespace

std::vector<AudioDeviceInfo> listAudioDevices() {
  std::vector<AudioDeviceInfo> out;
  if (Pa_Initialize() != paNoError) return out;
  int n = Pa_GetDeviceCount();
  int defIn = Pa_GetDefaultInputDevice();
  int defOut = Pa_GetDefaultOutputDevice();
  for (int i = 0; i < n; ++i) {
    const PaDeviceInfo* info = Pa_GetDeviceInfo(i);
    if (!info) continue;
    out.push_back({i, info->name ? info->name : "?", info->maxInputChannels,
                   info->maxOutputChannels, i == defIn, i == defOut});
  }
  Pa_Terminate();
  return out;
}

int pickSameDevice(const std::vector<std::string>& names,
                   const std::string& name, int count, int nth) {
  std::vector<int> same;
  for (size_t i = 0; i < names.size(); ++i) {
    if (names[i] == name) same.push_back(int(i));
  }
  if (int(same.size()) != count || nth < 0 || nth >= count) return -1;
  return same[size_t(nth)];
}

int findAudioDevice(const std::string& name, bool input) {
  const auto devs = listAudioDevices();
  auto usable = [&](const AudioDeviceInfo& d) {
    return input ? d.maxInputChannels > 0 : d.maxOutputChannels > 0;
  };
  for (const auto& d : devs) {
    if (usable(d) && d.name == name) return d.index;
  }
  for (const auto& d : devs) {
    if (usable(d) && d.name.rfind(name, 0) == 0) return d.index;
  }
  return -1;
}

std::unique_ptr<AudioBackend> makeDeviceBackend(const AudioConfig& cfg,
                                                SampleRing& rxRing,
                                                SampleRing& txRing) {
  return std::make_unique<DeviceBackend>(cfg, rxRing, txRing);
}

std::unique_ptr<AudioBackend> makeFileBackend(const std::string& replayPath,
                                              const std::string& recordPath,
                                              SampleRing& rxRing,
                                              SampleRing& txRing) {
  return std::make_unique<FileBackend>(replayPath, recordPath, rxRing, txRing);
}

}  // namespace skw
