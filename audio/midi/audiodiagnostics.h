//=============================================================================
//  MuseScore
//  Live audio engine diagnostics shared by the audio driver and the UI
//=============================================================================

#ifndef MS_AUDIODIAGNOSTICS_H
#define MS_AUDIODIAGNOSTICS_H

#include <atomic>

namespace Ms {

//---------------------------------------------------------
//   AudioDiagnostics
//    Written lock-free by the audio callback / MIDI reader,
//    read by the GUI. Loads are stored as per-mille of the
//    real-time budget (1000 = callback took as long as the
//    audio it produced).
//---------------------------------------------------------

struct AudioDiagnostics {
      static std::atomic<unsigned>& loadPermilleAverage() { static std::atomic<unsigned> v { 0 }; return v; }
      static std::atomic<unsigned>& loadPermillePeak()    { static std::atomic<unsigned> v { 0 }; return v; }
      // Callbacks that took longer than the audio they produced.
      static std::atomic<unsigned>& overruns()            { static std::atomic<unsigned> v { 0 }; return v; }
      // Underflows reported by the audio device (audible dropouts).
      static std::atomic<unsigned>& outputUnderflows()    { static std::atomic<unsigned> v { 0 }; return v; }
      // Times the MIDI input queue overflowed and dropped events.
      static std::atomic<unsigned>& midiInputOverflows()  { static std::atomic<unsigned> v { 0 }; return v; }
      static std::atomic<unsigned>& framesPerCallback()   { static std::atomic<unsigned> v { 0 }; return v; }

      static void recordCallback(double seconds, double budgetSeconds)
            {
            if (budgetSeconds <= 0.0)
                  return;
            const unsigned load = unsigned(seconds / budgetSeconds * 1000.0 + 0.5);
            // Exponential average over roughly the last 50 callbacks.
            const unsigned previous = loadPermilleAverage().load(std::memory_order_relaxed);
            loadPermilleAverage().store((previous * 49 + load) / 50, std::memory_order_relaxed);
            unsigned peak = loadPermillePeak().load(std::memory_order_relaxed);
            while (load > peak && !loadPermillePeak().compare_exchange_weak(peak, load, std::memory_order_relaxed)) {}
            if (load > 1000)
                  overruns().fetch_add(1, std::memory_order_relaxed);
            }

      static void reset()
            {
            loadPermilleAverage().store(0);
            loadPermillePeak().store(0);
            overruns().store(0);
            outputUnderflows().store(0);
            midiInputOverflows().store(0);
            }
      };

} // namespace Ms

#endif // MS_AUDIODIAGNOSTICS_H
