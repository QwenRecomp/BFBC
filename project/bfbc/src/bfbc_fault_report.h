// Host-side fault reporting for this project. The title can die without the runtime
// writing anything to the log (the process just leaves with an exception code), and
// there is no debugger on this machine, so the executable reports its own faults.
//
// Observation, plus one targeted repair: the vectored handler logs faults and otherwise
// continues the search, so whatever the runtime's own SEH handling does is unchanged. The one
// exception is described in the .cpp - an access into the *top* guard page of a guest thread
// stack, which titles legitimately touch on Xbox 360 hardware, is made valid and retried.
// BFBC_STACK_GUARD_REPAIR=0 turns that repair off again without a rebuild.

#pragma once

namespace bfbc {

/// Installs a vectored exception handler and a terminate handler that write to the
/// runtime log. Call once, after logging is initialized.
void InstallFaultReporting();

/// Write the guest call chain of the calling guest thread to the log, naming `reason` in
/// every line so it reads differently from a fault report. For use where the title takes
/// an action worth explaining: an import that ends the session with a dialog, for example.
/// The import's own log line shows only the wrapper that calls it, never the game code
/// that decided to. Safe to call on a host thread: it says so and returns.
void LogGuestCallChain(const char* reason);

/// Read the top guard page of the calling guest thread's own stack once, on purpose, so the
/// guard-page repair above is tested by something that always happens instead of only by the rare
/// title that needs it. Names `origin` in its lines. Call it from anywhere that runs on a guest
/// thread; it does nothing after the first call and nothing at all when the repair is switched off.
/// Measured on 2026-11-11 with this title: without the repair that deliberate read ends the run
/// within seconds; with it, the read returns the runtime's own stack fill and the title loads its
/// level normally. The fault costs four log lines.
void RunStackGuardSelfTest(const char* origin);

}  // namespace bfbc
