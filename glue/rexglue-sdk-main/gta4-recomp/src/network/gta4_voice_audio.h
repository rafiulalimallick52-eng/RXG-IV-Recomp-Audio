#pragma once

#include <memory>
#include <string>

#include <SDL3/SDL_hints.h>

namespace rex::system::xam {
class IVoiceAudioDevice;
class IVoiceSampleCodec;
}  // namespace rex::system::xam

namespace gta4::voice {

std::shared_ptr<rex::system::xam::IVoiceAudioDevice> CreateAudioDevice();
std::shared_ptr<rex::system::xam::IVoiceSampleCodec> CreateSampleCodec();

namespace detail {

// SDL's stream role is a process-wide hint, read when a stream opens (AAudio
// maps it to the stream usage). The voice endpoint needs the GameChat role,
// but leaving that hint set would give the game's main stream voice-call usage
// if SDL reopens it after an audio device error. Set it only around the voice
// open and restore the previous value afterwards.
class ScopedStreamRole {
 public:
  explicit ScopedStreamRole(const char* role) {
    const char* previous = SDL_GetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE);
    if (previous) {
      previous_ = previous;
      had_previous_ = true;
    }
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, role);
  }
  ~ScopedStreamRole() {
    if (had_previous_) {
      SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, previous_.c_str());
    } else {
      SDL_ResetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE);
    }
  }
  ScopedStreamRole(const ScopedStreamRole&) = delete;
  ScopedStreamRole& operator=(const ScopedStreamRole&) = delete;

 private:
  std::string previous_;
  bool had_previous_ = false;
};

struct VoiceDeviceLifecycleInputs {
  bool active = false;
  bool permission_granted = false;
  bool playback_device_available = false;
  bool capture_device_available = false;
  bool playback_stream_open = false;
  bool capture_stream_open = false;
  bool playback_stream_invalidated = false;
  bool capture_stream_invalidated = false;
};

struct VoiceDeviceLifecycleActions {
  bool close_playback = false;
  bool close_capture = false;
  bool open_playback = false;
  bool open_capture = false;
};

constexpr VoiceDeviceLifecycleActions EvaluateVoiceDeviceLifecycle(
    const VoiceDeviceLifecycleInputs& inputs) noexcept {
  const bool wants_playback = inputs.active && inputs.playback_device_available;
  const bool wants_capture =
      inputs.active && inputs.permission_granted && inputs.capture_device_available;
  return {
      .close_playback =
          inputs.playback_stream_open && (!wants_playback || inputs.playback_stream_invalidated),
      .close_capture =
          inputs.capture_stream_open && (!wants_capture || inputs.capture_stream_invalidated),
      .open_playback =
          wants_playback && (!inputs.playback_stream_open || inputs.playback_stream_invalidated),
      .open_capture =
          wants_capture && (!inputs.capture_stream_open || inputs.capture_stream_invalidated),
  };
}

}  // namespace detail

}  // namespace gta4::voice
