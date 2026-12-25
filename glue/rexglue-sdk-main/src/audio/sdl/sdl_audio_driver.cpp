/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <string>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <fmt/format.h>
#include <SDL3/SDL.h>

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_BOOL(audio_adaptive_buffer,true,"Audio","Rebuild a short audio queue after dropouts");
REXCVAR_DEFINE_BOOL(audio_low_latency, false, "Audio",
                    "Android: open AAudio in low-latency (MMAP) mode. Its buffer is a couple of "
                    "2 ms bursts, so any scheduling hiccup becomes a gap; the normal mode buffers "
                    "tens of milliseconds")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::audio::sdl {

namespace {

struct SDLSubsystemResult {
  bool success = false;
  std::string error;
};

void SDLCALL InitializeAudioSubsystem(void* userdata) {
  auto* result = static_cast<SDLSubsystemResult*>(userdata);
  result->success = SDL_InitSubSystem(SDL_INIT_AUDIO);
  if (!result->success) {
    result->error = SDL_GetError();
  }
}

void SDLCALL ShutdownAudioSubsystem(void*) {
  SDL_QuitSubSystem(SDL_INIT_AUDIO);
}

}  // namespace

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  assert_true(frames_queued_.empty());
  assert_true(frames_unused_.empty());
}

bool SDLAudioDriver::Initialize() {
  low_latency_=REXCVAR_GET(audio_low_latency);
  // Prevent SDL from interfering with timer resolution (causes FPS drops)
  SDL_SetHintWithPriority(SDL_HINT_TIMER_RESOLUTION, "0", SDL_HINT_OVERRIDE);

  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
  SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, low_latency_ ? "1" : "0");

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  SDLSubsystemResult subsystem_result;
  if (SDL_IsMainThread()) {
    InitializeAudioSubsystem(&subsystem_result);
  } else if (!SDL_RunOnMainThread(InitializeAudioSubsystem, &subsystem_result, true)) {
    REXAPU_ERROR(
        "SDL_RunOnMainThread() for audio initialization failed: {}; using paced silent "
        "fallback",
        SDL_GetError());
    silent_fallback_ = true;
    return true;
  }
  if (!subsystem_result.success) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}; using paced silent fallback",
                 subsystem_result.error);
    silent_fallback_ = true;
    return true;
  }
  sdl_initialized_ = true;

  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  SDL_AudioSpec preferred_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &preferred_spec, nullptr)) {
    REXAPU_INFO("Default playback device '{}' prefers {} Hz, {} channels, format {}",
                SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK), preferred_spec.freq,
                preferred_spec.channels, uint32_t(preferred_spec.format));
  } else {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() before open failed: {}", SDL_GetError());
  }

  // The callback can provide either the guest's six channels or its existing
  // stereo downmix. Select stereo before opening stereo-only devices so
  // CoreAudio never has to start an unsupported six-channel queue merely to
  // discover the physical layout.
  const bool prefer_stereo = preferred_spec.channels > 0 && preferred_spec.channels < 6;
  desired_spec.channels = prefer_stereo ? 2 : frame_channels_;
  sdl_device_channels_ = desired_spec.channels;
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    if (desired_spec.channels != 2) {
      REXAPU_WARN("SDL_OpenAudioDeviceStream() for {} channels failed: {}; retrying stereo",
                  desired_spec.channels, SDL_GetError());
      desired_spec.channels = 2;
      sdl_device_channels_ = 2;
      sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                              SDLCallback, this);
    }
    if (!sdl_stream_) {
      REXAPU_ERROR(
          "SDL_OpenAudioDeviceStream() stereo fallback failed: {}; using paced silent "
          "fallback",
          SDL_GetError());
      silent_fallback_ = true;
      return true;
    }
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}; using paced silent fallback",
                 SDL_GetError());
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    silent_fallback_ = true;
    return true;
  }

  int device_sample_frames = 0;
  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, &device_sample_frames)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
    device_sample_frames = 0;
  }
  device_sample_frames_ = device_sample_frames;

  SDL_AudioSpec stream_src_spec = {};
  SDL_AudioSpec stream_dst_spec = {};
  const bool have_stream_format = SDL_GetAudioStreamFormat(sdl_stream_, &stream_src_spec, &stream_dst_spec);
  REXAPU_INFO(
      "Opened playback stream with {} input channels; device is {} Hz, {} channels, format {}, "
      "{} sample frames per callback; stream src {} Hz/{} ch to dst {} Hz/{} ch{}",
      desired_spec.channels, obtained_spec.freq, obtained_spec.channels,
      uint32_t(obtained_spec.format), device_sample_frames_, stream_src_spec.freq,
      stream_src_spec.channels, stream_dst_spec.freq, stream_dst_spec.channels,
      have_stream_format &&
              (stream_src_spec.freq != stream_dst_spec.freq ||
               stream_src_spec.channels != stream_dst_spec.channels ||
               stream_src_spec.format != stream_dst_spec.format)
          ? " (SDL resampling/converting)"
          : "");

  if (!SDL_ResumeAudioStreamDevice(sdl_stream_)) {
    REXAPU_ERROR("SDL_ResumeAudioStreamDevice() failed: {}; using paced silent fallback",
                 SDL_GetError());
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    silent_fallback_ = true;
    return true;
  }

  return true;
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  if (silent_fallback_) {
    rex::thread::Sleep(std::chrono::microseconds(silent_frame_duration_microseconds_));
    const bool released = semaphore_->Release(1, nullptr);
    assert_true(released);
    return;
  }

  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame = nullptr;
  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    if (!frames_unused_.empty()) {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }
  if (!output_frame) {
    // Allocate outside the queue lock so the audio thread never waits on the
    // allocator while holding the queue.
    output_frame = new float[frame_samples_];
  }

  std::memcpy(output_frame, input_frame, frame_samples_ * sizeof(float));

  static uint32_t sdl_submit_count = 0;
  if (sdl_submit_count < 10) {
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X}", frame_ptr);
    sdl_submit_count++;
  }

  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    const auto now=std::chrono::steady_clock::now();
    if(last_submit_.time_since_epoch().count()&&now>=last_submit_)
      max_submit_gap_us_=std::max<uint64_t>(max_submit_gap_us_,std::chrono::duration_cast<std::chrono::microseconds>(now-last_submit_).count());
    last_submit_=now;
    frames_queued_.push(output_frame);
    PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(frames_queued_.size()));
  }
}

void SDLAudioDriver::Pause() {
  if (!sdl_stream_) {
    FlushQueuedFrames();
    return;
  }
  if (!SDL_PauseAudioStreamDevice(sdl_stream_)) {
    REXAPU_WARN("SDL_PauseAudioStreamDevice() failed: {}", SDL_GetError());
  }
  Flush();
}

void SDLAudioDriver::Resume() {
  if (sdl_stream_ && !SDL_ResumeAudioStreamDevice(sdl_stream_)) {
    REXAPU_WARN("SDL_ResumeAudioStreamDevice() failed: {}", SDL_GetError());
  }
}

void SDLAudioDriver::Flush() {
  if (!sdl_stream_) {
    FlushQueuedFrames();
    return;
  }
  if (!SDL_LockAudioStream(sdl_stream_)) {
    REXAPU_WARN("SDL_LockAudioStream() failed while flushing: {}", SDL_GetError());
    return;
  }
  FlushQueuedFrames();
  if (!SDL_ClearAudioStream(sdl_stream_)) {
    REXAPU_WARN("SDL_ClearAudioStream() failed: {}", SDL_GetError());
  }
  SDL_UnlockAudioStream(sdl_stream_);
}

void SDLAudioDriver::FlushQueuedFrames() {
  std::unique_lock<std::mutex> guard(frames_mutex_);
  rebuffer_policy_.Reset();
  last_submit_={};
  last_callback_={};
  max_submit_gap_us_=0;
  callback_duration_max_us_=callback_interval_max_us_=0;
  requested_bytes_=put_bytes_=0;
  occupancy_min_=occupancy_max_=0;
  occupancy_sampled_=false;
  silent_fills_=filled_blocks_=empty_fills_=refill_fills_=0;
  callback_count_=late_callbacks_=stalled_callbacks_=0;
  starvation_window_start_=std::chrono::steady_clock::now();
  next_starvation_report_=starvation_window_start_+std::chrono::seconds(10);
  while (!frames_queued_.empty()) {
    frames_unused_.push(frames_queued_.front());
    frames_queued_.pop();
  }
}

void SDLAudioDriver::Shutdown() {
  silent_fallback_ = false;
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  if (sdl_initialized_) {
    if (SDL_IsMainThread()) {
      ShutdownAudioSubsystem(nullptr);
    } else if (!SDL_RunOnMainThread(ShutdownAudioSubsystem, nullptr, true)) {
      REXAPU_ERROR("SDL_RunOnMainThread() for audio shutdown failed: {}", SDL_GetError());
    }
    sdl_initialized_ = false;
  }
  std::unique_lock<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  const auto callback_begin = std::chrono::steady_clock::now();
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const int sample_count =
      static_cast<int>(channel_samples_ * std::max<uint8_t>(driver->sdl_device_channels_, 1));
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  // Keep empty-queue starvation distinct from intentional refill silence.
  // Logging happens once per window at the end of the callback, outside the
  // queue mutex, so it cannot delay the producer or the rest of this pull.
  const bool adaptive = REXCVAR_GET(audio_adaptive_buffer);
  const bool muted = REXCVAR_GET(audio_mute);
  const int requested_this_call = std::max(additional_amount, 0);

  while (additional_amount > 0) {
    std::unique_lock<std::mutex> guard(driver->frames_mutex_);
    const size_t queued = driver->frames_queued_.size();
    if (!driver->occupancy_sampled_) {
      driver->occupancy_min_ = driver->occupancy_max_ = queued;
      driver->occupancy_sampled_ = true;
    } else {
      driver->occupancy_min_ = std::min(driver->occupancy_min_, queued);
      driver->occupancy_max_ = std::max(driver->occupancy_max_, queued);
    }
    const auto decision = driver->rebuffer_policy_.Next(queued, adaptive);
    if (decision != AudioQueueDecision::kPlay) {
      ++driver->silent_fills_;
      if (decision == AudioQueueDecision::kEmpty) {
        ++driver->empty_fills_;
      } else {
        ++driver->refill_fills_;
      }
      guard.unlock();
      std::memset(data, 0, len);
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      ++driver->filled_blocks_;
      auto buffer = driver->frames_queued_.front();
      driver->frames_queued_.pop();
      guard.unlock();  // Conversion/driver calls must never block the guest audio producer.
      if (muted) {
        std::memset(data, 0, len);
      } else {
        switch (driver->sdl_device_channels_) {
          case 2:
            conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_);
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
      }
      const bool submitted = SDL_PutAudioStreamData(stream, data, len);
      {
        std::lock_guard lock(driver->frames_mutex_);
        driver->frames_unused_.push(buffer);
        if (submitted) {
          driver->put_bytes_ += static_cast<uint64_t>(len);
        }
      }
      if (!submitted) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        // The copied guest frame has been consumed even if device submission
        // fails. Losing its credit permanently can starve the guest mixer.
        const bool released = driver->semaphore_->Release(1, nullptr);
        assert_true(released);
        break;
      }
      const bool released = driver->semaphore_->Release(1, nullptr);
      assert_true(released);
      additional_amount -= len;
    }
  }
  SDL_stack_free(data);

  // One compact line per window with the callback timing, queue depth, silence
  // and format state needed to separate producer stalls, SDL/AAudio pull timing
  // and resampling on the device. Device/HAL latency is not visible from here.
  const auto callback_end = std::chrono::steady_clock::now();
  uint32_t callbacks = 0, late = 0, stalled = 0;
  uint32_t filled = 0, silence = 0, empty = 0, refill = 0;
  uint64_t req_bytes = 0, put_bytes = 0;
  double cb_ms_max = 0.0, cb_gap_ms_max = 0.0, prod_gap_ms_max = 0.0;
  size_t q_min = 0, q_max = 0, q_now = 0;
  int64_t window_ms = 0;
  bool report = false;
  {
    std::lock_guard<std::mutex> guard(driver->frames_mutex_);
    ++driver->callback_count_;
    const uint64_t duration_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(callback_end - callback_begin)
            .count());
    driver->callback_duration_max_us_ = std::max(driver->callback_duration_max_us_, duration_us);
    if (driver->last_callback_ != std::chrono::steady_clock::time_point{}) {
      const uint64_t interval_us = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::microseconds>(callback_begin -
                                                                driver->last_callback_)
              .count());
      driver->callback_interval_max_us_ = std::max(driver->callback_interval_max_us_, interval_us);
      if (interval_us > 40000) {
        ++driver->late_callbacks_;
      }
      if (interval_us > 100000) {
        ++driver->stalled_callbacks_;
      }
    }
    driver->last_callback_ = callback_begin;
    driver->requested_bytes_ += static_cast<uint64_t>(requested_this_call);
    if (callback_end >= driver->next_starvation_report_) {
      report = true;
      callbacks = driver->callback_count_;
      late = driver->late_callbacks_;
      stalled = driver->stalled_callbacks_;
      silence = driver->silent_fills_;
      filled = driver->filled_blocks_;
      empty = driver->empty_fills_;
      refill = driver->refill_fills_;
      req_bytes = driver->requested_bytes_;
      put_bytes = driver->put_bytes_;
      cb_ms_max = driver->callback_duration_max_us_ / 1000.0;
      cb_gap_ms_max = driver->callback_interval_max_us_ / 1000.0;
      prod_gap_ms_max = driver->max_submit_gap_us_ / 1000.0;
      q_min = driver->occupancy_sampled_ ? driver->occupancy_min_ : 0;
      q_max = driver->occupancy_sampled_ ? driver->occupancy_max_ : 0;
      q_now = driver->frames_queued_.size();
      window_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      callback_end - driver->starvation_window_start_)
                      .count();
      driver->silent_fills_ = driver->filled_blocks_ = driver->empty_fills_ = driver->refill_fills_ = 0;
      driver->callback_count_ = driver->late_callbacks_ = driver->stalled_callbacks_ = 0;
      driver->callback_duration_max_us_ = driver->callback_interval_max_us_ = 0;
      driver->requested_bytes_ = driver->put_bytes_ = 0;
      driver->occupancy_min_ = driver->occupancy_max_ = 0;
      driver->occupancy_sampled_ = false;
      driver->max_submit_gap_us_ = 0;
      driver->starvation_window_start_ = callback_end;
      driver->next_starvation_report_ = callback_end + std::chrono::seconds(10);
    }
  }
  if (!report) {
    return;
  }

  // These SDL calls run on the device thread that already holds the stream
  // lock (recursive) and run after this pull has been submitted.
  SDL_AudioSpec src_spec = {};
  SDL_AudioSpec dst_spec = {};
  int sdl_queued_frames = -1;
  int resample = 0;
  if (SDL_GetAudioStreamFormat(stream, &src_spec, &dst_spec)) {
    const int src_frame_bytes = SDL_AUDIO_FRAMESIZE(src_spec);
    const int queued_bytes = SDL_GetAudioStreamQueued(stream);
    if (src_frame_bytes > 0 && queued_bytes >= 0) {
      sdl_queued_frames = queued_bytes / src_frame_bytes;
    }
    resample = (src_spec.freq != dst_spec.freq || src_spec.channels != dst_spec.channels ||
                src_spec.format != dst_spec.format)
                   ? 1
                   : 0;
  }
  const double queued_ms =
      (static_cast<double>(q_now) * channel_samples_ + std::max(sdl_queued_frames, 0)) * 1000.0 /
      frame_frequency_;
  const bool anomaly = silence > 0 || late > 0 || stalled > 0;
  const auto line = fmt::format(
      "audio: 10s callbacks={} late={}/{} cb_ms_max={:.2f} cb_gap_ms_max={:.1f} blocks={} "
      "filled={} silence={} empty_queue={} refill_wait={} q_min={} q_max={} q_now={} "
      "sdl_q_frames={} prod_gap_ms_max={:.1f} req_bytes={} put_bytes={} src={}Hz/{}ch "
      "dst={}Hz/{}ch resample={} dev_frames={} queued_ms={:.1f} adaptive={} "
      "recovery_blocks={} low_latency={} window_ms={}",
      callbacks, late, stalled, cb_ms_max, cb_gap_ms_max, filled + silence, filled, silence, empty,
      refill, q_min, q_max, q_now, sdl_queued_frames, prod_gap_ms_max, req_bytes, put_bytes,
      src_spec.freq, src_spec.channels, dst_spec.freq, dst_spec.channels, resample,
      driver->device_sample_frames_, queued_ms, adaptive, driver->rebuffer_policy_.target_blocks(),
      driver->low_latency_, window_ms);
  if (anomaly) {
    REXAPU_WARN("{}", line);
  } else {
    REXAPU_INFO("{}", line);
  }
}

}  // namespace rex::audio::sdl
