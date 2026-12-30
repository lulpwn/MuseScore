//=============================================================================
//  MusE Score
//  Linux Music Score Editor
//
//  Copyright (C) 2002-2007 Werner Schweer and others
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

#if defined(Q_OS_WIN)
  #include <windows.h>
  #include <mmsystem.h>
#endif

#if defined(Q_OS_MAC) || defined(Q_OS_WIN)
  #include "portmidi/porttime/porttime.h"
#else
  #include <porttime.h>
#endif

#include "pm.h"
#include "audio/midi/audiodiagnostics.h"
#include "mscore/preferences.h"
#include "mscore/musescore.h"
#include "mscore/seq.h"

namespace Ms {

// Live input is used to audition a physical keyboard as well as for note
// entry.  The old 20 ms polling cadence added up to a full 20 ms before a
// note could even reach the synth, which is very noticeable when playing a
// VST. Keep the poll inexpensive, but service it at a musical-input rate.
static constexpr int MIDI_INPUT_POLL_INTERVAL_MS = 2;
static constexpr int MIN_MIDI_INPUT_BUFFER_EVENTS = 4096;

//---------------------------------------------------------
//   PortMidiDriver
//---------------------------------------------------------

PortMidiDriver::PortMidiDriver(Seq* s)
  : MidiDriver(s)
      {
      inputId = -1;
      outputId = -1;
      timer = 0;
      inputStream = 0;
      outputStream = 0;
      }

PortMidiDriver::~PortMidiDriver()
      {
      if (timer) {
            timer->stop();
            delete timer;
            timer = nullptr;
            }
      if (inputStream) {
            Pm_Close(inputStream);
            inputStream = nullptr;
            }
      if (outputStream) {
            Pm_Close(outputStream);
            outputStream = nullptr;
            }
      // Pm_CountDevices() initializes PortMidi lazily and its Windows backend
      // keeps that initial device list until Pm_Terminate().  Without this
      // teardown, rebuilding the audio driver merely reuses stale descriptors:
      // plugged-in keyboards do not appear and unplugged ones remain visible.
      // All streams must be closed before resetting the global enumeration.
      Pt_Stop();
      Pm_Terminate();
      }

//---------------------------------------------------------
//   init
//    return false on error
//---------------------------------------------------------

bool PortMidiDriver::init()
      {
      // Device listing can initialize PortMidi without an active driver,
      // particularly when no devices were available on the previous refresh.
      // Rebuild that cached enumeration before this new driver opens streams.
      Q_ASSERT(!inputStream && !outputStream && !timer);
      Pm_Terminate();
      Pm_Initialize();
      inputId = getDeviceIn(preferences.getString(PREF_IO_PORTMIDI_INPUTDEVICE)); // Note: allow init even if inputId == pmNoDevice, in case of output
      outputId = getDeviceOut(preferences.getString(PREF_IO_PORTMIDI_OUTPUTDEVICE)); // Note: allow init even if outputId == pmNoDevice, since input is more important than output.
      bool autoGrabbing = false;
      if ((inputId == -1) && (preferences.getString(PREF_IO_PORTMIDI_INPUTDEVICE) != " ")) {
            inputId = Pm_GetDefaultInputDeviceID();
            autoGrabbing = true;
            }
      // do not automatically grab the same device as both input and output
      if (autoGrabbing && (outputId != -1)) {
            const PmDeviceInfo* info = Pm_GetDeviceInfo(inputId);
            QString portmidiInputDevice;
            if (info && (info->input))
                  portmidiInputDevice = QString(info->interf) + "," + QString(info->name);
            if (portmidiInputDevice == preferences.getString(PREF_IO_PORTMIDI_OUTPUTDEVICE))
                  inputId = -1;
            }
      if ((inputId == pmNoDevice) && (outputId == pmNoDevice) && (preferences.getString(PREF_IO_PORTMIDI_INPUTDEVICE) != " "))
            return false;
      static const int DRIVER_INFO = 0;
      static const int TIME_INFO = 0;

      Pt_Start(MIDI_INPUT_POLL_INTERVAL_MS, 0, 0);

      if (inputId != pmNoDevice) {
            // Input is read on the GUI thread. A small queue overflows while
            // the GUI is briefly busy (score layout, plug-in editor drawing),
            // and PortMidi then drops every event, notes included, until the
            // queue is drained. Digital pianos also send continuous pedal and
            // high-resolution velocity data, so keep generous headroom.
            PmError error = Pm_OpenInput(&inputStream,
               inputId,
               (void*)DRIVER_INFO,
               qMax(MIN_MIDI_INPUT_BUFFER_EVENTS, preferences.getInt(PREF_IO_PORTMIDI_INPUTBUFFERCOUNT)),
               ((PmTimeProcPtr) Pt_Time),
               (void*)TIME_INFO);
            if (error != pmNoError) {
                  const char* p = Pm_GetErrorText(error);
                  qDebug("PortMidi: open input (id=%d) failed: %s", int(inputId), p);
                  Pt_Stop();
                  return false;
                  }
            Pm_SetFilter(inputStream, PM_FILT_ACTIVE | PM_FILT_CLOCK | PM_FILT_SYSEX);
            PmEvent buffer[1];
            while (Pm_Poll(inputStream) > 0)
                  Pm_Read(inputStream, buffer, 1);
            }

      if (outputId != pmNoDevice) {
            PmError error = Pm_OpenOutput(&outputStream,
               outputId,
               (void*)DRIVER_INFO,
               preferences.getInt(PREF_IO_PORTMIDI_OUTPUTBUFFERCOUNT),
               ((PmTimeProcPtr) Pt_Time),
               (void*)TIME_INFO,
               preferences.getInt(PREF_IO_PORTMIDI_OUTPUTLATENCYMILLISECONDS));
            if (error != pmNoError) {
                  const char* p = Pm_GetErrorText(error);
                  qDebug("PortMidi: open output (id=%d) failed: %s", int(outputId), p);
                  Pt_Stop();
                  return false;
                  }
            }

      timer = new QTimer();
      timer->setTimerType(Qt::PreciseTimer);
      timer->setInterval(MIDI_INPUT_POLL_INTERVAL_MS);
      timer->start();
      timer->connect(timer, SIGNAL(timeout()), seq, SLOT(midiInputReady()));
      return true;
      }

//---------------------------------------------------------
//   registerOutPort
//---------------------------------------------------------

Port PortMidiDriver::registerOutPort(const QString&)
      {
      return Port();
      }

//---------------------------------------------------------
//   registerInPort
//---------------------------------------------------------

Port PortMidiDriver::registerInPort(const QString&)
      {
      return Port();
      }

//---------------------------------------------------------
//   getInputPollFd
//---------------------------------------------------------

void PortMidiDriver::getInputPollFd(struct pollfd**, int* n)
      {
      *n = 0;
      }

//---------------------------------------------------------
//   getOutputPollFd
//---------------------------------------------------------

void PortMidiDriver::getOutputPollFd(struct pollfd**, int* n)
      {
      *n = 0;
      }

//---------------------------------------------------------
//   read
//---------------------------------------------------------

void PortMidiDriver::read()
      {
      if (!inputStream)
            return;
      PmEvent buffer[1];
      while (Pm_Poll(inputStream) > 0) {
            int n = Pm_Read(inputStream, buffer, 1);
            if (n == pmBufferOverflow) {
                  AudioDiagnostics::midiInputOverflows().fetch_add(1, std::memory_order_relaxed);
                  continue;
                  }
            if (n > 0) {
                  int status  = Pm_MessageStatus(buffer[0].message);
                  int type    = status & 0xF0;
                  int channel = status & 0x0F;
                  if (type == ME_NOTEON) {
                        int pitch = Pm_MessageData1(buffer[0].message);
                        int velo = Pm_MessageData2(buffer[0].message);
                        mscore->midiNoteReceived(channel, pitch, velo);
                        }
                  else if (type == ME_NOTEOFF) {
                        int pitch = Pm_MessageData1(buffer[0].message);
                        (void)Pm_MessageData2(buffer[0].message); // read but ignore
                        mscore->midiNoteReceived(channel, pitch, 0);
                        }
                  else if (type == ME_CONTROLLER) {
                        int param = Pm_MessageData1(buffer[0].message);
                        int value = Pm_MessageData2(buffer[0].message);
                        mscore->midiCtrlReceived(param, value);
                        }
                  }
            }
      }

//---------------------------------------------------------
//   write
//---------------------------------------------------------

void PortMidiDriver::write(const Event&)
      {
      }

//---------------------------------------------------------
//   deviceInList
//---------------------------------------------------------

QStringList PortMidiDriver::deviceInList()
      {
      QStringList il;
      int interf = Pm_CountDevices();
      for (PmDeviceID id = 0; id < interf; id++) {
            const PmDeviceInfo* info = Pm_GetDeviceInfo((PmDeviceID)id);
            if (info && info->input)
                il.append(QString(info->interf) + "," + QString(info->name));
            }
      return il;
      }

//---------------------------------------------------------
//   deviceOutList
//---------------------------------------------------------

QStringList PortMidiDriver::deviceOutList()
      {
      QStringList ol;
      int interf = Pm_CountDevices();
      for (PmDeviceID id = 0; id < interf; id++) {
            const PmDeviceInfo* info = Pm_GetDeviceInfo((PmDeviceID)id);
            if (info && info->output)
                ol.append(QString(info->interf) + "," + QString(info->name));
            }
      return ol;
      }

//---------------------------------------------------------
//   getDeviceIn
//---------------------------------------------------------

int PortMidiDriver::getDeviceIn(const QString& interfaceAndName)
      {
      int interf = Pm_CountDevices();
      for (int id = 0; id < interf; id++) {
            const PmDeviceInfo* info = Pm_GetDeviceInfo((PmDeviceID)id);
            if (info->input) {
                  if (QString(info->interf) + "," + QString(info->name) == interfaceAndName)
                        return id;
                  }
            }
      return -1;
      }

//---------------------------------------------------------
//   getDeviceOut
//---------------------------------------------------------

int PortMidiDriver::getDeviceOut(const QString& interfaceAndName)
      {
      int interf = Pm_CountDevices();
      for (int id = 0; id < interf; id++) {
            const PmDeviceInfo* info = Pm_GetDeviceInfo((PmDeviceID)id);
            if (info->output) {
                  if (QString(info->interf) + "," + QString(info->name) == interfaceAndName)
                        return id;
                  }
            }
      return -1;
      }

//---------------------------------------------------------
//   isSameCoreMidiIacBus
//    determines if both the input and output devices are the same shared CoreMIDI "IAC" bus
//---------------------------------------------------------

bool PortMidiDriver::isSameCoreMidiIacBus(const QString& inInterfaceAndName, const QString& outInterfaceAndName)
      {
      int interf = Pm_CountDevices();
      const PmDeviceInfo* inInfo = 0;
      const PmDeviceInfo* outInfo = 0;
      for (PmDeviceID id = 0; id < interf; id++) {
            const PmDeviceInfo* info = Pm_GetDeviceInfo((PmDeviceID)id);
            if (info->input && inInterfaceAndName.contains(info->name))
                  inInfo = info;
            if (info->output && outInterfaceAndName.contains(info->name))
                  outInfo = info;
            }

      if (inInfo && outInfo &&
          QString(inInfo->interf) == "CoreMIDI" && QString(outInfo->interf) == "CoreMIDI" &&
          inInterfaceAndName.contains("IAC") && outInterfaceAndName == inInterfaceAndName)
            return true;
      else
            return false;
      }
}

