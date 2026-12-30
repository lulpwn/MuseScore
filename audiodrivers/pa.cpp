//=============================================================================
//  MusE Score
//  Linux Music Score Editor
//
//  Copyright (C) 2002-2010 Werner Schweer and others
//
//  This program is free software; you can redistribute it and/or modify
//  it under the terms of the GNU General Public License version 2.
//
//  This program is distributed in the hope that it will be useful,
//  but WITHOUT ANY WARRANTY; without even the implied warranty of
//  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//  GNU General Public License for more details.
//
//  You should have received a copy of the GNU General Public License
//  along with this program; if not, write to the Free Software
//  Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
//=============================================================================

#include "pa.h"

#include <portaudio.h>

#include <QSettings>

#include <algorithm>
#include <atomic>
#include <chrono>

#include "audio/midi/audiodiagnostics.h"

#if defined(_M_X64) || defined(_M_IX86) || defined(__SSE__)
#include <xmmintrin.h>
#define MS_HAVE_SSE_MXCSR 1
#endif

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <avrt.h>
#ifdef _MSC_VER
#pragma comment(lib, "avrt.lib")
#endif
#endif

#ifdef USE_ALSA
#include "alsa.h"
#include "alsamidi.h"
#endif

#include "mididriver.h"

#include "libmscore/score.h"

#include "mscore/preferences.h"
#include "mscore/seq.h"

#ifdef USE_PORTMIDI
#include "pm.h"
#endif

namespace Ms {

static PaStream* stream;
static std::atomic<unsigned long> outputUnderflows { 0 };
// Do not leave the live audio callback size to the Windows MME default,
// which can be several dozen milliseconds.  256 frames is about 5.3 ms at
// 48 kHz and keeps CPU use bounded without the old run-time buffer setting.
static constexpr unsigned long DEFAULT_LIVE_AUDIO_BUFFER_FRAMES = 256;

//---------------------------------------------------------
//   defaultOutputDevice
//    PortAudio's global default on Windows is MME, which has
//    ~90 ms of output latency. Prefer the WASAPI default output.
//---------------------------------------------------------

static PaDeviceIndex defaultOutputDevice()
      {
#ifdef Q_OS_WIN
      const PaHostApiIndex wasapi = Pa_HostApiTypeIdToHostApiIndex(paWASAPI);
      if (wasapi >= 0) {
            const PaHostApiInfo* info = Pa_GetHostApiInfo(wasapi);
            if (info && info->defaultOutputDevice != paNoDevice)
                  return info->defaultOutputDevice;
            }
#endif
      return Pa_GetDefaultOutputDevice();
      }

//---------------------------------------------------------
//   isLowLatencyHostApi
//    Host APIs whose stream latency follows the requested
//    latency closely. MME and DirectSound need large buffers
//    to play without dropouts, so they keep their own default.
//---------------------------------------------------------

static bool isLowLatencyHostApi(PaHostApiTypeId type)
      {
      return type == paASIO || type == paWASAPI || type == paWDMKS
          || type == paCoreAudio || type == paALSA || type == paJACK;
      }

//---------------------------------------------------------
//   suggestedOutputLatency
//---------------------------------------------------------

static PaTime suggestedOutputLatency(const PaDeviceInfo* di, unsigned long bufferFrames, double sampleRate)
      {
      const PaHostApiInfo* api = Pa_GetHostApiInfo(di->hostApi);
      if (!api || !isLowLatencyHostApi(api->type) || sampleRate <= 0.0)
            return di->defaultLowOutputLatency;
      // Ask for the latency of the chosen buffer size, so that the buffer
      // setting controls the real delay instead of only the callback size.
      // PortAudio rounds this up to the minimum the device supports.
      return double(bufferFrames) / sampleRate;
      }

//---------------------------------------------------------
//   framesPerCallback
//    WASAPI (shared) and ASIO run at a period fixed by Windows'
//    audio engine or the ASIO driver panel, e.g. 480 frames per
//    10 ms. A fixed callback size that does not divide it (512)
//    makes PortAudio call back irregularly: sometimes twice in one
//    period, leaving half the time for a heavy VST and crackling.
//    Letting PortAudio follow the device period gives one evenly
//    timed callback per period at the same latency.
//---------------------------------------------------------

static unsigned long framesPerCallback(const PaDeviceInfo* di, unsigned long bufferFrames)
      {
      const PaHostApiInfo* api = di ? Pa_GetHostApiInfo(di->hostApi) : nullptr;
      if (api && (api->type == paWASAPI || api->type == paASIO))
            return paFramesPerBufferUnspecified;
      return bufferFrames;
      }

//---------------------------------------------------------
//   paCallback
//---------------------------------------------------------

//---------------------------------------------------------
//   prepareAudioThread
//    Give the audio callback thread the treatment a DAW or a
//    plug-in's standalone app gives its own audio thread. Done
//    once per thread; PortAudio keeps one thread per stream.
//---------------------------------------------------------

static void prepareAudioThread()
      {
      thread_local bool prepared = false;
      if (prepared)
            return;
      prepared = true;
#ifdef Q_OS_WIN
      // MMCSS "Pro Audio": real-time scheduling class, so the thread is
      // not preempted by the GUI or parked on an efficiency core.
      DWORD taskIndex = 0;
      HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
      if (task)
            AvSetMmThreadPriority(task, AVRT_PRIORITY_HIGH);
      else
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#ifdef THREAD_POWER_THROTTLING_CURRENT_VERSION
      // Opt out of EcoQoS power throttling (Windows 11 otherwise may run
      // the thread at reduced clock speed or on an E-core).
      THREAD_POWER_THROTTLING_STATE throttling {};
      throttling.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
      throttling.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
      throttling.StateMask = 0;
      SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &throttling, sizeof(throttling));
#endif
      qDebug("Portaudio: audio thread MMCSS %s", task ? "Pro Audio" : "unavailable");
#endif
      }

int paCallback(const void*, void* out, long unsigned frames,
   const PaStreamCallbackTimeInfo*, PaStreamCallbackFlags statusFlags, void* userData)
      {
      const auto start = std::chrono::steady_clock::now();
      prepareAudioThread();
#ifdef MS_HAVE_SSE_MXCSR
      // Flush denormals to zero (FTZ | DAZ). Decaying voices and reverb
      // tails otherwise produce denormal floats, which are many times
      // slower to compute. Re-applied every callback because hosted
      // plug-ins may change MXCSR.
      _mm_setcsr(_mm_getcsr() | 0x8040);
#endif
      if (statusFlags & paOutputUnderflow) {
            outputUnderflows.fetch_add(1, std::memory_order_relaxed);
            AudioDiagnostics::outputUnderflows().fetch_add(1, std::memory_order_relaxed);
            }
      seq->setInitialMillisecondTimestampWithLatency();
      seq->process((unsigned)frames, (float*)out);

      const Portaudio* driver = static_cast<const Portaudio*>(userData);
      const int sampleRate = driver ? driver->sampleRate() : 0;
      if (sampleRate > 0) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            AudioDiagnostics::framesPerCallback().store(unsigned(frames), std::memory_order_relaxed);
            AudioDiagnostics::recordCallback(elapsed, double(frames) / sampleRate);
            }
      return 0;
      }

//---------------------------------------------------------
//   Portaudio
//---------------------------------------------------------

Portaudio::Portaudio(Seq* s)
   : Driver(s)
      {
      _sampleRate = 48000;    // will be replaced by device default sample rate
      initialized = false;
      state       = Transport::STOP;
      seekflag    = false;
      pos = 0;
      startTime = 0.0;
      midiDriver  = 0;
      }

//---------------------------------------------------------
//   ~Portaudio
//---------------------------------------------------------

Portaudio::~Portaudio()
      {
      if (initialized) {
            PaError err = Pa_CloseStream(stream);
            if (err != paNoError)
                  qDebug("Portaudio close stream failed: %s", Pa_GetErrorText(err));
            Pa_Terminate();
            if (midiDriver)
                  delete midiDriver;
            }
      }

//---------------------------------------------------------
//   init
//    return false on error
//---------------------------------------------------------

bool Portaudio::init(bool)
      {
      PaError err = Pa_Initialize();
      if (err != paNoError) {
            qDebug("Portaudio initialize failed: %s", Pa_GetErrorText(err));
            return false;
            }
      initialized = true;
      if (MScore::debugMode)
            qDebug("using PortAudio Version: %s", Pa_GetVersionText());

      PaDeviceIndex idx = preferences.getInt(PREF_IO_PORTAUDIO_DEVICE);
      if (idx < 0) {
            idx = defaultOutputDevice();
            qDebug("No device selected.  PortAudio detected %d devices.  Will use the default device (index %d).", Pa_GetDeviceCount(), idx);
            }

      const PaDeviceInfo* di = Pa_GetDeviceInfo(idx);

      // Select the default output device if the saved device is unavailable.
      if (di == nullptr || di->maxOutputChannels < 1) {
            idx = defaultOutputDevice();
            di = Pa_GetDeviceInfo(idx);
            }

      if (!di)
            return false;    // Portaudio is not properly initialized; disable audio
      _sampleRate = int(di->defaultSampleRate);

      /* Open an audio I/O stream. */
      struct PaStreamParameters out;
      memset(&out, 0, sizeof(out));

      out.device           = idx;
      out.channelCount     = 2;
      out.sampleFormat     = paFloat32;
      const int configuredBufferFrames = preferences.getInt(PREF_IO_PORTAUDIO_BUFFERFRAMES);
      _bufferFrames        = configuredBufferFrames > 0
                           ? unsigned long(configuredBufferFrames)
                           : DEFAULT_LIVE_AUDIO_BUFFER_FRAMES;
      out.suggestedLatency = suggestedOutputLatency(di, _bufferFrames, _sampleRate);
      out.hostApiSpecificStreamInfo = 0;

      outputUnderflows.store(0, std::memory_order_relaxed);
      err = Pa_OpenStream(&stream, 0, &out, double(_sampleRate), framesPerCallback(di, _bufferFrames),
                          paNoFlag, paCallback, (void*)this);
      if (err != paNoError) {
            // fall back to default device:
            out.device = defaultOutputDevice();
            di = Pa_GetDeviceInfo(out.device);
            if (!di)
                  return false;
            _sampleRate = int(di->defaultSampleRate);
            out.suggestedLatency = suggestedOutputLatency(di, _bufferFrames, _sampleRate);
            err = Pa_OpenStream(&stream, 0, &out, double(_sampleRate), framesPerCallback(di, _bufferFrames),
                                paNoFlag, paCallback, (void*)this);
            if (err != paNoError) {
                  qDebug("Portaudio open stream %d failed: %s", idx, Pa_GetErrorText(err));
                  return false;
                  }
            }
      const PaStreamInfo* si = Pa_GetStreamInfo(stream);
      if (si)
            _sampleRate = int(si->sampleRate);
      _outputLatencyMs = (si ? si->outputLatency : out.suggestedLatency) * 1000.0;
      const PaHostApiInfo* apiInfo = Pa_GetHostApiInfo(di->hostApi);
      _hostApiName = apiInfo ? QString::fromLocal8Bit(apiInfo->name) : QString();
      qDebug("Portaudio: %s, buffer %lu frames, output latency %.1f ms",
             qPrintable(_hostApiName), _bufferFrames, _outputLatencyMs);
#ifdef USE_ALSA
      midiDriver = new AlsaMidiDriver(seq);
#endif
#ifdef USE_PORTMIDI
      midiDriver = new PortMidiDriver(seq);
#endif
      if (midiDriver && !midiDriver->init()) {
            qDebug("Init midi driver failed");
            delete midiDriver;
            midiDriver = 0;
#ifdef USE_PORTMIDI
            return true;                  // return OK for audio driver; midi is only input
#else
            return false;
#endif
            }
      return true;
      }

//---------------------------------------------------------
//   apiList
//---------------------------------------------------------

QStringList Portaudio::apiList() const
      {
      QStringList al;

      PaHostApiIndex apis = Pa_GetHostApiCount();
      for (PaHostApiIndex i = 0; i < apis; ++i) {
            const PaHostApiInfo* info = Pa_GetHostApiInfo(i);
            if (info)
                  al.append(QString::fromLocal8Bit(info->name));
            }
      return al;
      }

//---------------------------------------------------------
//   deviceList
//---------------------------------------------------------

QStringList Portaudio::deviceList(int apiIdx)
      {
      QStringList dl;
      const PaHostApiInfo* info = Pa_GetHostApiInfo(apiIdx);
      if (info) {
            for (int i = 0; i < info->deviceCount; ++i) {
                  PaDeviceIndex idx = Pa_HostApiDeviceIndexToDeviceIndex(apiIdx, i);
                  const PaDeviceInfo* di = Pa_GetDeviceInfo(idx);
                  if (di)
                        dl.append(QString::fromLocal8Bit(di->name));
                  }
            }
      return dl;
      }

//---------------------------------------------------------
//   deviceIndex
//---------------------------------------------------------

int Portaudio::deviceIndex(int apiIdx, int apiDevIdx)
      {
      return Pa_HostApiDeviceIndexToDeviceIndex(apiIdx, apiDevIdx);
      }

//---------------------------------------------------------
//   start
//---------------------------------------------------------

bool Portaudio::start(bool)
      {
      PaError err = Pa_StartStream(stream);
      if (err != paNoError) {
            qDebug("Portaudio: start stream failed: %s", Pa_GetErrorText(err));
            return false;
            }
      return true;
      }

//---------------------------------------------------------
//   stop
//---------------------------------------------------------

bool Portaudio::stop()
      {
      const double cpuLoad = stream ? Pa_GetStreamCpuLoad(stream) : 0.0;
      PaError err = Pa_StopStream(stream);      // sometimes the program hangs here on exit
      if (err != paNoError) {
            qDebug("Portaudio: stop failed: %s", Pa_GetErrorText(err));
            return false;
            }
      const unsigned long underruns = outputUnderflows.load(std::memory_order_relaxed);
      qDebug("Portaudio: stopped (CPU load %.1f%%, output underflows %lu)", cpuLoad * 100.0, underruns);
      return true;
      }

//---------------------------------------------------------
//   framePos
//---------------------------------------------------------

int Portaudio::framePos() const
      {
      return 0;
      }

//---------------------------------------------------------
//   startTransport
//---------------------------------------------------------

void Portaudio::startTransport()
      {
      state = Transport::PLAY;
      }

//---------------------------------------------------------
//   stopTransport
//---------------------------------------------------------

void Portaudio::stopTransport()
      {
      state = Transport::STOP;
      }

//---------------------------------------------------------
//   getState
//---------------------------------------------------------

Transport Portaudio::getState()
      {
      return state;
      }

//---------------------------------------------------------
//   midiRead
//---------------------------------------------------------

void Portaudio::midiRead()
      {
      if (midiDriver)
            midiDriver->read();
      }

//---------------------------------------------------------
//   putEvent
//---------------------------------------------------------

#ifdef USE_PORTMIDI

// Prevent killing sequencer with wrong data
#define less128(__less) ((__less >=0 && __less <= 127) ? __less : 0)

// TODO: this was copied from Jack version...I'd like to eventually unify these two, so that they handle midi event types in the same manner
void Portaudio::putEvent(const NPlayEvent& e, unsigned framePos)
      {
      PortMidiDriver* portMidiDriver = static_cast<PortMidiDriver*>(midiDriver);
      if (!portMidiDriver || !portMidiDriver->getOutputStream() || !portMidiDriver->canOutput())
            return;

      int portIdx = seq->score()->midiPort(e.channel());
      int chan    = seq->score()->midiChannel(e.channel());

      if (portIdx < 0 ) {
            qDebug("Portaudio::putEvent: invalid port %d", portIdx);
            return;
            }

      if (midiOutputTrace) {
            int a     = e.dataA();
            int b     = e.dataB();
            qDebug("MidiOut<%d>: Portaudio: %02x %02x %02x, chan: %i", portIdx, e.type(), a, b, chan);
            }

      switch(e.type()) {
            case ME_NOTEON:
            case ME_NOTEOFF:
            case ME_POLYAFTER:
            case ME_CONTROLLER:
                  // Catch CTRL_PROGRAM and let other ME_CONTROLLER events to go
                  if (e.dataA() == CTRL_PROGRAM) {
                        // Convert CTRL_PROGRAM event to ME_PROGRAM
                        int msg = Pm_Message(ME_PROGRAM | chan, less128(e.dataB()), 0);
                        PmError error = Pm_WriteShort(portMidiDriver->getOutputStream(), seq->getCurrentMillisecondTimestampWithLatency(framePos), msg);
                        if (error != pmNoError) {
                              qDebug("Portaudio: error %d", error);
                              return;
                              }
                        break;
                        }
                  // fall through
            case ME_PITCHBEND:
                  {
                  int msg = Pm_Message(e.type() | chan, less128(e.dataA()), less128(e.dataB()));
                  PmError error = Pm_WriteShort(portMidiDriver->getOutputStream(), seq->getCurrentMillisecondTimestampWithLatency(framePos), msg);
                  if (error != pmNoError) {
                        qDebug("Portaudio: error %d", error);
                        return;
                        }
                  }
                  break;

            case ME_PROGRAM:
            case ME_AFTERTOUCH:
                  {
                  int msg = Pm_Message(e.type() | chan, less128(e.dataA()), 0);
                  PmError error = Pm_WriteShort(portMidiDriver->getOutputStream(), seq->getCurrentMillisecondTimestampWithLatency(framePos), msg);
                  if (error != pmNoError) {
                        qDebug("Portaudio: error %d", error);
                        return;
                        }
                  }
                  break;
            case ME_SONGPOS:
            case ME_CLOCK:
            case ME_START:
            case ME_CONTINUE:
            case ME_STOP:
                  qDebug("Portaudio: event type %x not supported", e.type());
                  break;
            }
      }
#endif

//---------------------------------------------------------
//   currentApi
//---------------------------------------------------------

int Portaudio::currentApi() const
      {
      PaDeviceIndex idx = preferences.getInt(PREF_IO_PORTAUDIO_DEVICE);
      if (idx < 0)
            idx = defaultOutputDevice();

      for (int api = 0; api < Pa_GetHostApiCount(); ++api) {
            const PaHostApiInfo* info = Pa_GetHostApiInfo(api);
            if (info) {
                  for (int k = 0; k < info->deviceCount; ++k) {
                        PaDeviceIndex i = Pa_HostApiDeviceIndexToDeviceIndex(api, k);
                        if (i == idx)
                              return api;
                        }
                  }
            }
      qDebug("Portaudio: no current api found for device %d", idx);
      return -1;
      }

//---------------------------------------------------------
//   currentDevice
//---------------------------------------------------------

int Portaudio::currentDevice() const
      {
      PaDeviceIndex idx = preferences.getInt(PREF_IO_PORTAUDIO_DEVICE);
      if (idx < 0)
            idx = defaultOutputDevice();

      for (int api = 0; api < Pa_GetHostApiCount(); ++api) {
            const PaHostApiInfo* info = Pa_GetHostApiInfo(api);
            if (info) {
                  for (int k = 0; k < info->deviceCount; ++k) {
                        PaDeviceIndex i = Pa_HostApiDeviceIndexToDeviceIndex(api, k);
                        if (i == idx)
                              return k;
                        }
                  }
            }
      qDebug("Portaudio: no current ApiDevice found for device %d", idx);
      return -1;
      }
}

