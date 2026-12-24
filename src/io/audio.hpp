// Audio I/O: PortAudio duplex device backend and file replay/record backend,
// both feeding the same SPSC rings (ARCHITECTURE.md thread model).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "io/ring.hpp"

namespace skw {

struct AudioDeviceInfo {
  int index;
  std::string name;
  int maxInputChannels;
  int maxOutputChannels;
  bool defaultInput;
  bool defaultOutput;
};

// Lists PortAudio devices (initializes/terminates PortAudio internally).
std::vector<AudioDeviceInfo> listAudioDevices();

// Abstract audio transport. start() begins moving samples:
//   RX direction: source -> rxRing (producer side)
//   TX direction: txRing -> sink   (consumer side)
class AudioBackend {
 public:
  virtual ~AudioBackend() = default;
  virtual bool start() = 0;
  virtual void stop() = 0;
  // File backends: true when the replay source is exhausted AND the TX ring
  // has been fully drained. Device backends: always false.
  virtual bool finished() = 0;
  // Time from a sample leaving the TX ring (the audio callback consumed
  // it) to it leaving the DAC, as the driver reports it. PTT release
  // waits this long after the ring drains. File backends: 0.
  virtual double outputLatencySec() const { return 0.0; }
  // False once the transport has stopped moving samples (device unplugged,
  // driver stalled, never started). Poll from one thread. File: true.
  virtual bool alive() { return true; }
  // Names of the devices start() opened.
  virtual std::string inputName() const { return {}; }
  virtual std::string outputName() const { return {}; }
  // What reopens those SAME devices after a loss - never whatever the
  // system default, or a similar name, has become since.
  virtual struct AudioConfig reopenConfig() const;
};

struct AudioConfig {
  int inputDevice = -1;   // -1 = default
  int outputDevice = -1;
  // Non-empty: open the device with this name (Config::inputDeviceName),
  // resolved at start(); the stream refuses to start if it is missing
  // rather than falling back to some other device. An index given as well
  // picks between devices of the same name, and is ignored if the device
  // now at that index is called something else.
  std::string inputName;
  std::string outputName;
  // For reopening: the names must match exactly, and `Count` devices must
  // carry them (0: any number), of which the `Nth` is the one. With two
  // identical USB codecs and one unplugged there is no telling which is
  // left, and the wrong one is another radio.
  bool exactNames = false;
  int inputCount = 0, inputNth = 0;
  int outputCount = 0, outputNth = 0;
  double inputGainDb = 0.0;
  // (No output gain here: the worker applies output_gain_db, once, so
  // --record WAVs carry the level the radio gets.)
  // Optional second copy of the (gain-scaled) input for the GUI's
  // waterfall and level meter, so they keep moving while the worker is
  // busy decoding. Written from the audio callback; excess is dropped.
  SampleRing* rxTap = nullptr;
};

inline AudioConfig AudioBackend::reopenConfig() const { return {}; }

// Position in `names` of the device to reopen (see AudioConfig), or -1.
int pickSameDevice(const std::vector<std::string>& names,
                   const std::string& name, int count, int nth);

// Current PortAudio index of the device called `name` that has input
// (input=true) or output channels: exact name first, then the first name
// that starts with it. -1 when there is none.
int findAudioDevice(const std::string& name, bool input);

// Real-time duplex PortAudio stream at kFsAudio.
std::unique_ptr<AudioBackend> makeDeviceBackend(const AudioConfig& cfg,
                                                SampleRing& rxRing,
                                                SampleRing& txRing);

// File-driven backend: the replayPath WAV (required; start() fails
// without a readable 48 kHz file) feeds rxRing in real-time-sized chunks
// without sleeping; txRing drains to recordPath (may be empty -> discard).
std::unique_ptr<AudioBackend> makeFileBackend(const std::string& replayPath,
                                              const std::string& recordPath,
                                              SampleRing& rxRing,
                                              SampleRing& txRing);

}  // namespace skw
