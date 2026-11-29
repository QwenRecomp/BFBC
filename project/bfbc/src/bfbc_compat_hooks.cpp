// Title-side compatibility shims. See bfbc_compat_hooks.h for why the import table
// of this executable is the place to fix host-side gaps, and REPORT.md E11-E12 for
// the runtime evidence behind each entry.

#include "bfbc_compat_hooks.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "bfbc_log.h"
#include "bfbc_fault_report.h"

#include <windows.h>
#include <psapi.h>

// SDK 0.11 moved the hook and logging headers into directories (docs:reference/api.md) and no
// longer publishes a kernel log category, so this file logs through its own (see bfbc_log.h).
// PPCFunc, which is what an import slot holds, is now declared in rex/ppc/recompiled_code.h.
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

// Up to 0.10 the REX_HOOK_RAW macro wrote the header of a guest-callable function. It is gone, and what
// it produced is still the right shape: an import slot holds a PPCFunc, which rex/ppc/recompiled_code.h
// :24-26 declares at global scope as void (PPCContext& ctx, u8* base). This macro is that header, with
// the parameter names the bodies below already use, and it is deliberately a plain function - these are
// not registered with the runtime anywhere, they are written into the title's import slots by
// PatchImportSlot further down, which is how this layer has worked since it was written.
#define BFBC_GUEST_FUNCTION(name) void name(PPCContext& ctx, u8* base)

namespace {

// --- IoDismountVolumeByFileHandle -------------------------------------------------
// rexruntime 0.10.0.24 logs `IoDismountVolumeByFileHandle(0x...) - stub` and returns
// a failure status.
//
// What the guest does with it: BFBC's drive probe (guest sub_8292BDA0, generated as
// project/bfbc/generated/default/bfbc_recomp.143.cpp) creates GAME:\dvd-prb on the
// game volume, writes a small record (magic 0x58544126, a KeQuerySystemTime
// timestamp, a version field), marks the file delete-on-close, and then dismounts the
// volume it just wrote to. The dismount call tail-jumps to the epilogue, so the
// *dismount status is this function's return value*. With the stub's failure the
// guest stops right there and the process exits with 0x80000003 (STATUS_BREAKPOINT);
// the title imports DbgBreakPoint, which is how its own fatal path leaves the
// process.
//
// The volume in question is a plain directory mount made by the VFS
// (\Device\Harddisk0\Partition1 -> game_data_root), so there is nothing to
// dismount and no media to re-read: success is what this call means for us.
BFBC_GUEST_FUNCTION(bfbc_IoDismountVolumeByFileHandle) {
  (void)base;
  BFBC_LOG_WARN("bfbc compat: IoDismountVolumeByFileHandle(0x{:08X}) -> STATUS_SUCCESS",
               ctx.r3.u32);
  ctx.r3.u64 = 0;  // STATUS_SUCCESS
}

// --- DbgBreakPoint ---------------------------------------------------------------
// This title imports DbgBreakPoint (thunk 0x82B30160) and uses it as its fatal-error
// path: rexruntime runs a real host __debugbreak(), so with no debugger attached the
// process simply dies with 0x80000003 (STATUS_BREAKPOINT) and the log ends with no
// explanation. Logging the guest return address shows which part of the game decided
// this was fatal, and returning instead of breaking lets us see how far it gets after
// that decision.
BFBC_GUEST_FUNCTION(bfbc_DbgBreakPoint) {
  (void)base;
  BFBC_LOG_WARN(
      "bfbc compat: guest DbgBreakPoint called from guest 0x{:08X} "
      "(r3=0x{:08X} r4=0x{:08X} r5=0x{:08X} sp=0x{:08X}) -> returning instead of breaking",
      static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r1.u32);
}

// --- KeBugCheck / KeBugCheckEx ---------------------------------------------------
// The title bug-checks (~12 call sites; thunks 0x82B2FD90 and 0x82B30170). The
// runtime prints `*** STOP: <code> (p1, p2, p3, p4)` and then calls
// rex::debug::Break(), which leaves the process with 0x80000003 and says nothing
// about *which* check fired or from where. Logging the arguments plus the guest
// return address identifies the exact game code that gave up; the original runtime
// implementation is still called so the behaviour is unchanged.
PPCFunc* g_original_KeBugCheck = nullptr;
PPCFunc* g_original_KeBugCheckEx = nullptr;

BFBC_GUEST_FUNCTION(bfbc_KeBugCheck) {
  (void)base;
  BFBC_LOG_WARN("bfbc compat: guest KeBugCheck(code=0x{:08X}) from guest 0x{:08X} (guest sp=0x{:08X})",
               ctx.r3.u32, static_cast<uint32_t>(ctx.lr), ctx.r1.u32);
  if (g_original_KeBugCheck) g_original_KeBugCheck(ctx, base);
}

BFBC_GUEST_FUNCTION(bfbc_KeBugCheckEx) {
  (void)base;
  BFBC_LOG_WARN(
      "bfbc compat: guest KeBugCheckEx(code=0x{:08X}, {:#X}, {:#X}, {:#X}, {:#X}) from guest "
      "0x{:08X} (guest sp=0x{:08X})",
      ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, static_cast<uint32_t>(ctx.lr),
      ctx.r1.u32);
  if (g_original_KeBugCheckEx) g_original_KeBugCheckEx(ctx, base);
}

// --- The disc probe file: GAME:\dvd-prb -----------------------------------------
// The probe writes a record to the game volume (magic 0x58544126, a
// KeQuerySystemTime timestamp, a version — see the note above) and elsewhere reads a
// signed blob back from it: NtCreateFile(GENERIC_READ|GENERIC_WRITE) -> XeCryptSha ->
// XeKeysConsolePrivateKeySign (a runtime stub) -> NtReadFile 1024 bytes -> a 644-byte
// copy into an object (generated/default/bfbc_recomp.139.cpp:27480-27556). The host
// keeps the game device read-only, so the create fails with 0xC0000022; with
// --allow_game_relative_writes the file is created but stays empty, so the read-back
// finds nothing. Either way the title takes its exit path (REPORT.md E21-E22).
//
// So serve that one file from memory: writes land in a buffer, reads come back from
// it, and nothing is written under extracted/. Only a path containing "dvd-prb" is
// intercepted, and only our own handle is serviced, so normal file IO is untouched.
// The guest-memory helpers are defined further down this file; these two are needed by
// the event hooks below, so name them here (same namespace, same signatures).
uint32_t GuestLoadU32(uint8_t* base, uint32_t addr);
bool LooksLikeGuestPointer(uint32_t addr);

// --- KeInitializeEvent / KeSetEvent: KEVENTs the title keeps inline ---------------
// A run that reached the level handover died inside the runtime, not in the game's own
// code (REPORT.md E54, logs/bfbc_098.log):
//
//   exception 0xC0000005 ... rexruntime.dll!?Set@XEvent@system@rex@@...+0x8
//       (info0=0x0 info1=0xFFFFFFFFFFFFFFFF)
//     rexruntime.dll!?xeKeSetEvent@xboxkrnl@kernel@rex@@...+0x54
//     bfbc.exe!0xD45E13 -> generated code of guest sub_82486220 (resolved through the
//       link map; the chain continues sub_82486990 -> sub_821D1F78 -> ... -> the
//       title's async worker thread entry sub_82342E18)
//
// rex/system/xevent.h settles what both sides mean: `struct X_KEVENT { X_DISPATCH_HEADER
// header; }` is 16 bytes of *guest* memory, while `XEvent` is a host object the runtime
// looks up by that address. So a KEVENT the title created inside one of its own
// structures and never passed to KeInitializeEvent has no host object behind it, and the
// call into XEvent::Set runs on the missing object - the fault address 0xFFFF...FFFF is
// the object, not the guest pointer. Real hardware needs no such lookup: the XDK kernel
// works from the inline DISPATCH_HEADER itself.
//
// This is an observation-and-tolerance pair, not a fix pretending to be complete: record
// every event the title does initialize, and for a KeSetEvent on an address that was
// never initialized report the caller and the header bytes and skip the call instead of
// faulting. The log then says which event, which code set it, and what its header
// actually held - which is what decides whether inline emulation is needed as well.
PPCFunc* g_original_KeInitializeEvent = nullptr;
PPCFunc* g_original_KeSetEvent = nullptr;

// Guest addresses the title initialized as events. KeInitializeEvent is not hot, and the
// set of events a title uses is small, so a flat list is the cheapest correct answer.
std::vector<uint32_t> g_initialized_events;
int g_inline_event_reports = 0;
int g_inline_event_faults = 0;

bool EventWasInitialized(uint32_t address) {
  return std::find(g_initialized_events.begin(), g_initialized_events.end(), address) !=
         g_initialized_events.end();
}

BFBC_GUEST_FUNCTION(bfbc_KeInitializeEvent) {
  if (LooksLikeGuestPointer(ctx.r3.u32) && g_initialized_events.size() < 4096) {
    g_initialized_events.push_back(ctx.r3.u32);
  }
  if (g_original_KeInitializeEvent) g_original_KeInitializeEvent(ctx, base);
}

BFBC_GUEST_FUNCTION(bfbc_KeSetEvent) {
  const uint32_t event = ctx.r3.u32;
  if (!LooksLikeGuestPointer(event)) {
    BFBC_LOG_WARN("bfbc compat: KeSetEvent from guest 0x{:08X} on unusable event 0x{:08X}, skipped",
                 static_cast<uint32_t>(ctx.lr), event);
    ctx.r3.u64 = 0;
    return;
  }
  if (!EventWasInitialized(event)) {
    // X_DISPATCH_HEADER: { u8 type; u8 absolute; u16 size; be<u32> signal_state; ... }
    const uint32_t header0 = GuestLoadU32(base, event);
    const uint32_t header1 = GuestLoadU32(base, event + 4);
    if (g_inline_event_reports < 40) {
      ++g_inline_event_reports;
      BFBC_LOG_WARN(
          "bfbc compat: KeSetEvent on KEVENT 0x{:08X} never passed to KeInitializeEvent "
          "(header 0x{:08X} 0x{:08X}) from guest 0x{:08X}, priority={}, wait={}; {} "
          "(initialized events seen: {})",
          event, header0, header1, static_cast<uint32_t>(ctx.lr), ctx.r4.u32, ctx.r5.u32,
          (header0 == 0u || header0 == 0xFFFFFFFFu) ? "header is unset, skipping the call"
                                                   : "header is set, forwarding guarded",
          g_initialized_events.size());
    }
    if (header0 == 0u || header0 == 0xFFFFFFFFu) {
      ctx.r3.u64 = 0;  // "the event was not already set", which is what the guest reads back
      return;
    }
    // Forwarding is *not* known to be safe here, and guessing from the header bytes was
    // proved wrong: the same fault (XEvent::Set+0x8 reading 0xFFFFFFFFFFFFFFFF, entered
    // from xeKeSetEvent) came back on a later path, right after the title resumed a
    // saved game (logs/bfbc_103.log, 23:49:08) with a populated header, so a header that
    // looks set does not mean the runtime has an object behind the address. Contain the
    // call instead of predicting it: an access violation inside the runtime's own event
    // code is reported and turned into "not already set", which is the value the guest
    // reads when the event was clear.
    if (g_original_KeSetEvent) {
      __try {
        g_original_KeSetEvent(ctx, base);
      } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        if (g_inline_event_faults < 40) {
          ++g_inline_event_faults;
          BFBC_LOG_WARN(
              "bfbc compat: KeSetEvent on KEVENT 0x{:08X} faulted inside the runtime "
              "(no object behind an inline event) from guest 0x{:08X}; skipped",
              event, static_cast<uint32_t>(ctx.lr));
        }
        ctx.r3.u64 = 0;
        return;
      }
    }
    return;
  }
  // The guarded forward above covers the untracked case only; logs/bfbc_105.log shows the
  // same fault arriving on a path this hook does not distinguish (the title reaches the
  // import through its own thunk, __imp__sub_821890D8). Contain every forward, whatever
  // the event's history looks like: the cost is one swallowed call, the alternative is a
  // dead game in the middle of a level the player is playing.
  if (!g_original_KeSetEvent) return;
  __try {
    g_original_KeSetEvent(ctx, base);
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
    if (g_inline_event_faults < 40) {
      ++g_inline_event_faults;
      BFBC_LOG_WARN(
          "bfbc compat: KeSetEvent on KEVENT 0x{:08X} faulted inside the runtime "
          "(no object behind an inline event) from guest 0x{:08X}; skipped",
          event, static_cast<uint32_t>(ctx.lr));
    }
    ctx.r3.u64 = 0;
  }
}

PPCFunc* g_original_NtCreateFile = nullptr;
PPCFunc* g_original_NtWriteFile = nullptr;
PPCFunc* g_original_NtReadFile = nullptr;
PPCFunc* g_original_NtQueryInformationFile = nullptr;
PPCFunc* g_original_NtSetInformationFile = nullptr;
PPCFunc* g_original_NtClose = nullptr;

constexpr uint32_t kStatusSuccess = 0x00000000;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008;
constexpr uint32_t kStatusInfoLengthMismatch = 0xC0000004;
constexpr uint32_t kStatusNotSupported = 0xC00000BB;
constexpr uint32_t kFileOpened = 5;
constexpr uint32_t kFileCreated = 1;

// What a served file looks like. The title reads a 644-byte record at offset 2048 of
// GAME:\dvd-prb (generated/default/bfbc_recomp.139.cpp:27521-27556), so the file has to
// be at least that long — a short read is a perfectly plausible way for it to give up,
// and until now the in-memory file was zero bytes long. It is also reported as
// FILE_OPENED rather than FILE_CREATED: to this title "created" means "this volume has
// no protected region to read back".
constexpr size_t kServedFileSize = 3072;
constexpr uint8_t kServedFill = 0x2A;

// Files the host cannot give the title, served from memory. Handles stay away from
// the runtime's 0xF8xxxxxx range so a real handle is never confused with ours.
constexpr uint32_t kVirtualHandleBase = 0xF9000000;

struct VirtualFile {
  uint32_t handle = 0;
  std::vector<uint8_t> data;
};

VirtualFile g_virtual_files[8];

VirtualFile* FindVirtualFile(uint32_t handle) {
  for (auto& file : g_virtual_files) {
    if (file.handle != 0 && file.handle == handle) return &file;
  }
  return nullptr;
}

VirtualFile* TakeVirtualFileSlot() {
  for (auto& file : g_virtual_files) {
    if (file.handle != 0) continue;
    file.handle = kVirtualHandleBase + static_cast<uint32_t>(&file - g_virtual_files);
    return &file;
  }
  return nullptr;
}

// Guest memory is host-visible as base + guest address; the >= 0xE0000000 window is a
// physical page mapped one host page further out, exactly as the generated code's
// REX_PHYS_HOST_OFFSET does (generated/default/bfbc_pch.h:120).
uint8_t* GuestHost(uint8_t* base, uint32_t addr) {
  return base + addr + (addr >= 0xE0000000u ? 0x1000u : 0u);
}

uint16_t GuestLoadU16(uint8_t* base, uint32_t addr) {
  uint16_t value;
  std::memcpy(&value, GuestHost(base, addr), sizeof(value));
  return static_cast<uint16_t>(__builtin_bswap16(value));
}

uint32_t GuestLoadU32(uint8_t* base, uint32_t addr) {
  uint32_t value;
  std::memcpy(&value, GuestHost(base, addr), sizeof(value));
  return __builtin_bswap32(value);
}

void GuestStoreU32(uint8_t* base, uint32_t addr, uint32_t value) {
  const uint32_t big = __builtin_bswap32(value);
  std::memcpy(GuestHost(base, addr), &big, sizeof(big));
}

void GuestStoreU64(uint8_t* base, uint32_t addr, uint64_t value) {
  GuestStoreU32(base, addr, static_cast<uint32_t>(value >> 32));
  GuestStoreU32(base, addr + 4, static_cast<uint32_t>(value));
}

// The XDK (32-bit) layouts, from refs/rexglue-src/include/rex/system/xio.h:88-127 and the
// runtime's own decode at xboxkrnl_io.cpp:120-125:
//   OBJECT_ATTRIBUTES { HANDLE RootDirectory; @0x0  PANSI_STRING Name; @0x4  ULONG Attr; @0xC }
//   ANSI_STRING       { USHORT Length; USHORT MaximumLength; PSTR Buffer; } — Buffer at +4
// and the name is **ANSI**, not UTF-16. An earlier version of this file followed +8 and
// decoded UTF-16, which is why a path the VFS had just resolved came back undecoded.
// An unguarded read of a value the title passed as a pointer is itself an access
// violation — which the runtime then reports as a *guest* fault, so check the shape
// before following it.
bool LooksLikeGuestPointer(uint32_t addr) {
  return addr >= 0x00100000u && addr < 0xE0000000u;
}

std::string GuestAnsiStringOf(uint8_t* base, uint32_t address) {
  if (!LooksLikeGuestPointer(address)) return {};
  const uint32_t bytes = GuestLoadU16(base, address);
  const uint32_t buffer = GuestLoadU32(base, address + 4);
  if (!LooksLikeGuestPointer(buffer) || bytes == 0 || bytes > 2048) return {};
  std::string text;
  for (uint32_t offset = 0; offset < bytes; ++offset) {
    const char ch = static_cast<char>(GuestHost(base, buffer + offset)[0]);
    text.push_back((ch >= 0x20 && ch < 0x7F) ? ch : '?');
  }
  return text;
}

std::string GuestPathOf(uint8_t* base, uint32_t object_attributes) {
  if (!LooksLikeGuestPointer(object_attributes)) return {};
  return GuestAnsiStringOf(base, GuestLoadU32(base, object_attributes + 4));
}

// IO_STATUS_BLOCK { NTSTATUS Status; ULONG Information; } — fill it as the kernel would.
void SetIoStatus(uint8_t* base, uint32_t io_status_block, uint32_t status, uint32_t information) {
  if (!LooksLikeGuestPointer(io_status_block)) return;
  GuestStoreU32(base, io_status_block, status);
  GuestStoreU32(base, io_status_block + 4, information);
}

void FillIoStatus(uint8_t* base, uint32_t io_status_block, uint32_t information) {
  SetIoStatus(base, io_status_block, kStatusSuccess, information);
}

// The first bytes a read served: enough to tell the fill pattern from real structure
// when the title goes on to interpret the buffer.
std::string HeadOf(const std::vector<uint8_t>& data, uint64_t offset, uint32_t length) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string text;
  for (uint32_t i = 0; i < length && i < 16 && offset + i < data.size(); ++i) {
    if (i != 0) text.push_back(' ');
    text.push_back(kHex[data[static_cast<size_t>(offset) + i] >> 4]);
    text.push_back(kHex[data[static_cast<size_t>(offset) + i] & 0xF]);
  }
  return text;
}

// --- Seeing every file operation the title makes ---------------------------------
// The runtime traces NtCreateFile, but not NtOpenFile, NtQueryDirectoryFile,
// NtQueryFullAttributesFile, NtQueryVolumeInformationFile or NtDeviceIoControlFile — and
// those are how a title *discovers* its own data. The last thing this title does before
// it gives up is resolve GAME:\dist\xenon twice (logs/bfbc_037.log:83, 11 ms before the
// bug check) with no log line for the call that did it, so the answer to "what did it ask
// for and what did it get" was invisible. These shims pass through to the runtime
// unchanged and report both sides of the call.
PPCFunc* g_original_NtOpenFile = nullptr;
PPCFunc* g_original_NtQueryDirectoryFile = nullptr;
PPCFunc* g_original_NtQueryFullAttributesFile = nullptr;
PPCFunc* g_original_NtQueryVolumeInformationFile = nullptr;
PPCFunc* g_original_NtDeviceIoControlFile = nullptr;

// Just getting to the main menu spends ~250 of these (the .fbrb archives, config.zz, the
// overlay, the fonts), so a cap near that number hides exactly what is interesting next: what
// a *level* loads. The cap is reported once when reached so a silent stop is never mistaken
// for "the title touched no files".
//
// Raised from 6,000 on 2026-11-09, on measurement rather than feel. The first session to
// reach the campaign's end (logs/bfbc_154.log, 23 minutes of play) spent the whole budget at
// 22:15, six minutes in: everything after that - the later levels, the weapon archives, the
// rmcsave:\PROF_SAVE writes near the end - was invisible, and the only levels the log could
// name were the ones touched before the cap. Any bug the player now reports will be a
// late-game one, so a budget that stops mid-campaign would hide the evidence for it. The
// observed rate is about 1,000 entries a minute, which puts a full campaign near 60,000.
constexpr uint32_t kFileOpLogLimit = 60000;
uint32_t g_file_ops_logged = 0;
bool g_file_op_cap_reported = false;

// A cap that stops everything also hides the only lines worth having once it is reached.
// In logs/bfbc_146.log the verbose budget ran out at 20:30:22 and the title showed its
// disc-error dialog at 20:35:14, so the call that actually failed was never recorded.
// Failures get their own, much smaller budget instead.
constexpr uint32_t kFileFailureLogLimit = 200;
uint32_t g_file_failures_logged = 0;

// How the console answered a use-after-close, and why it is capped (see the repair site in
// PassThroughFileCall, which explains the mechanism and points at REPORT.md E65).
constexpr uint32_t kClosedHandleRepairLimit = 50;
uint32_t g_closed_handle_repairs = 0;

// Who a live file handle belongs to, and why a close from anyone else is wrong.
//
// XKernel's handle table is per-thread: NtCreateFile hands a number out in the *calling*
// thread's table, and another thread can only reach the object through NtDuplicateObject -
// which this title calls exactly once, at startup, for a process handle (logs/bfbc_158.log
// line 67). The host emulation gives the title one process-wide table, so a number that is
// free in one thread is instantly reusable by another, and a close left over from a handle's
// previous occupant then destroys a file a different thread is using.
//
// Measured, not inferred (logs/bfbc_158.log, REPORT.md E74). Line 5624: the game thread
// t17528 opens GAME:\dist\xenon\async\ondemand_sounds-00.fbrb and is handed 0xF8000214.
// Line 5635: thread t9768 closes 0xF8000214 - the same thread had already closed that exact
// number three times in the preceding half second (lines 5565, 5579, 5591), each time
// belonging to an earlier occupant of the number. Line 5640: t17528's next call through its
// own handle answers STATUS_INVALID_HANDLE 0xC0000008. Line 5641: XamShowDirtyDiscErrorUI,
// which is the "Disc Read Error" dialog. That one thread closes this one number six times in
// four minutes, so the corruption is frequent, not a curiosity.
//
// So keep a table of the file handles this shim has seen created and the thread each belongs
// to, and ignore a close of a live file handle arriving from any other thread. Handles this
// shim never saw created - synchronisation objects, whose repeated closes are normal - are not
// in the table and pass through untouched. An earlier version of this guard keyed on "another
// thread is inside a call with this handle right now": same event, observed a microsecond too
// late, and it fired zero times across eleven long sessions while the dialog kept happening.
//
// The table left is not quite enough, and logs/bfbc_273.log says why (REPORT.md E88). That run
// ends at the dialog, and the handle is the same 0xF8000214 as above. Line 5708: thread t3592
// closes its own 0xF8000214, successfully - the number is now free and the table forgets it.
// Line 5710: thread t32 asks for a close of 0xF8000214; the table is empty for that number, so
// there is nothing to recognise and the close is passed through. Line 5711: t3592 opens
// GAME:\dist\xenon\async\ondemand_sounds-00.fbrb and is handed 0xF8000214. Line 5713: *now*
// t32's close completes, destroying that file. Line 5716: t3592's next call through its own
// handle answers 0xC0000008, line 5718 the dialog. The guard decided correctly about the state it
// could see; the state simply changed between its decision and the close. Two things follow, and
// both are implemented below.
//
// 1. The decision and the close have to be one uninterrupted section, and an open has to take the
//    same section across the runtime call that hands the number out. Then no other guest thread can
//    take a number between another thread's decision about it and that decision's effect.
// 2. A number that is free right now still has a history: this layer saw its last occupant closed,
//    by a particular thread. A close of that number from a *different* thread is a leftover of the
//    previous occupant even while the table holds nothing, which is exactly the line 5710 case. So
//    keep the last few numbers closed by their owners and recognise that shape too. On a console
//    that caller would have been closing an object in its own table, never this file.
std::map<uint32_t, DWORD> g_file_handles;  // handle value -> thread it was created for
// Recursive because the failure check in PassThroughFileCall asks FileHandleOwner from inside a
// section the same thread already holds (a close that fails is worth reporting, and it is that
// section's own call).
std::recursive_mutex g_file_handles_mutex;
constexpr uint32_t kForeignClosesIgnoredLimit = 50;
uint32_t g_foreign_closes_ignored = 0;

// The numbers this layer saw closed by their owner, and the thread that closed them. Fixed size on
// purpose: the handful of threads that open files here cannot produce more history than this, and a
// growing table would turn a diagnostic into a memory cost. Only handles that were in the file table
// are recorded, so the normal repeated closes of synchronisation objects stay out of it.
struct ClosedNumberRecord {
  uint32_t handle = 0;
  DWORD closer = 0;
};
constexpr size_t kClosedNumberMemory = 64;
ClosedNumberRecord g_closed_numbers[kClosedNumberMemory];
size_t g_closed_numbers_next = 0;

// The second shape above, counted. Bounded in what it prints, but the total stays measurable.
constexpr uint32_t kStaleCloseIgnoredLimit = 50;
uint32_t g_stale_closes_ignored = 0;

// A call answered STATUS_INVALID_HANDLE for a handle this layer still has open for the calling
// thread: the runtime lost a live handle. The serialisation above is what prevents it; this counts
// and names it, so a prevention that stops working is a line in the log and not a silent dialog.
constexpr uint32_t kLostOpenHandleLimit = 10;
uint32_t g_lost_open_handles = 0;

// The control for the A/F. With BFBC_HANDLE_GUARD=0 the bookkeeping still runs and the same case is
// still identified and logged, but the close is passed through to the runtime instead of being ignored.
// That is how the short level-load probes can measure what the guard prevents, instead of arguing from
// older sessions that happened not to show it.
bool HandleGuardEnabled() {
  static const bool enabled = [] {
    char value[8] = {};
    if (GetEnvironmentVariableA("BFBC_HANDLE_GUARD", value, static_cast<DWORD>(sizeof(value))) == 0) {
      return true;
    }
    return value[0] != '0';
  }();
  return enabled;
}

void NoteFileHandleCreated(uint32_t handle) {
  if (handle == 0 || handle == 0xFFFFFFFFu) return;
  std::lock_guard<std::recursive_mutex> guard(g_file_handles_mutex);
  g_file_handles[handle] = GetCurrentThreadId();
}

// The caller holds g_file_handles_mutex. Only a handle that was in the file table is remembered, and
// forgetting it happens in the same section that decided the close, so the history cannot lag behind
// the table.
void ForgetFileHandleLocked(uint32_t handle) {
  const auto found = g_file_handles.find(handle);
  if (found == g_file_handles.end()) return;
  g_file_handles.erase(found);
  g_closed_numbers[g_closed_numbers_next] = ClosedNumberRecord{handle, GetCurrentThreadId()};
  g_closed_numbers_next = (g_closed_numbers_next + 1) % kClosedNumberMemory;
}

// The thread a tracked file handle belongs to, or 0 when this is not a handle this shim saw
// created (a synchronisation object, or something opened before the hooks were installed).
DWORD FileHandleOwner(uint32_t handle) {
  std::lock_guard<std::recursive_mutex> guard(g_file_handles_mutex);
  const auto found = g_file_handles.find(handle);
  return found == g_file_handles.end() ? 0u : found->second;
}

// The thread that last closed this number through this layer, or 0 when it never saw it closed.
DWORD LastCloserOfHandleLocked(uint32_t handle) {
  for (size_t index = 0; index < kClosedNumberMemory; ++index) {
    if (g_closed_numbers[index].handle == handle) return g_closed_numbers[index].closer;
  }
  return 0;
}

bool FileOpLogAllowed() {
  if (g_file_ops_logged >= kFileOpLogLimit) {
    if (!g_file_op_cap_reported) {
      g_file_op_cap_reported = true;
      BFBC_LOG_WARN("bfbc file: file-op logging stopped after {} entries (failures keep being "
                   "logged, up to {})",
                   g_file_ops_logged, kFileFailureLogLimit);
    }
    return false;
  }
  ++g_file_ops_logged;
  return true;
}

// Pass-through report for a handle the runtime owns. Its own trace covers some of these
// calls and never says what they answered, and the interesting fact here is an *absent*
// read — a file the title opened but never read — which is only visible if every read
// that did happen is on the record. `io_status_block` is where this call's
// PIO_STATUS_BLOCK is, or 0 if the call has none.
// The runtime can fault *inside* a file call it is implementing: the title passes an inline
// KEVENT (a 16-byte header it wrote itself, even on a guest stack at 0x1FFxxxxx) as the
// I/O completion event, and the runtime has no host object behind that address, so it faults
// in XEvent::Set. Two scripted runs died this way at 87 s and 93 s (logs/bfbc_113, 118:
// "exception 0xC0000005 at rexruntime.dll!0x259878 ... XEvent::Set" under xeKeSetEvent,
// reached from the title's async layer - not through the __imp__KeSetEvent slot, which every
// generated call goes through and which is already guarded). SEH cannot wrap this frame
// because it holds std::string (C2712), so the guarded forward is its own helper.
// Returning a failure status is a judgement call, not a proven-correct one: the title may
// then wait on an event that never gets set. A hang is recoverable and reportable; dying is not.
int g_file_forward_faults = 0;

bool CallRuntimeFileForward(PPCContext& ctx, uint8_t* base, PPCFunc* original) {
  if (!original) return true;
  __try {
    original(ctx, base);
    return true;
  }
  __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                           : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

void PassThroughFileCall(const char* label, PPCContext& ctx, uint8_t* base, PPCFunc* original,
                         uint32_t io_status_block, bool byte_offset_at_r10 = false,
                         bool accept_closed_handle = false) {
  const bool report = FileOpLogAllowed();
  // r3 is the handle on the way in and the NT status on the way out, so the handle has to
  // be kept to name the result line.
  const uint32_t handle = ctx.r3.u32;
  std::string suffix;
  if (report) {
    // NtReadFile/NtWriteFile take the position as a PLARGE_INTEGER in the 8th parameter,
    // so decode what it points at: which part of a 1.3 GF bundle the title reads is the
    // difference between reading a header and reading the level it wants.
    const uint64_t offset =
        byte_offset_at_r10 && LooksLikeGuestPointer(ctx.r10.u32)
            ? (static_cast<uint64_t>(GuestLoadU32(base, ctx.r10.u32)) << 32) |
                  GuestLoadU32(base, ctx.r10.u32 + 4)
            : 0;
    if (byte_offset_at_r10) suffix = " offset=" + std::to_string(offset);
    BFBC_LOG_WARN(
        "bfbc file: {} handle=0x{:08X} r4=0x{:08X} r5=0x{:08X} r6=0x{:08X} r7=0x{:08X} "
        "r8=0x{:08X} r9=0x{:08X} r10=0x{:08X}{} (from guest 0x{:08X})",
        label, handle, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32,
        ctx.r10.u32, suffix.c_str(), static_cast<uint32_t>(ctx.lr));
  }
  const bool forwarded = CallRuntimeFileForward(ctx, base, original);
  if (!forwarded) {
    // r3 carries the NT status out of these calls.
    ctx.r3.u64 = 0xC0000001;  // STATUS_UNSUCCESSFUL
    if (g_file_forward_faults < 20) {
      ++g_file_forward_faults;
      BFBC_LOG_WARN("bfbc file: {} faulted inside the runtime (no object behind an inline guest "
                   "KEVENT); returning 0xC0000001 (from guest 0x{:08X})",
                   label, static_cast<uint32_t>(ctx.lr));
    }
    return;
  }
  const uint32_t status = ctx.r3.u32;
  if (status == kStatusInvalidHandle) {
    // This layer still has that file open for the calling thread, and the runtime says the handle is
    // not valid: a live handle was lost. The serialised open/close is what keeps this from happening,
    // so the line is the alarm for that protection having stopped working - and it names the call, the
    // handle and the thread, which is everything an in-place re-open and retry would need.
    const DWORD owner = FileHandleOwner(handle);
    if (owner != 0 && owner == GetCurrentThreadId() && g_lost_open_handles < kLostOpenHandleLimit) {
      ++g_lost_open_handles;
      BFBC_LOG_WARN("bfbc file: {} handle=0x{:08X} answered STATUS_INVALID_HANDLE while this layer "
                   "still holds that file open for this thread - the runtime lost a live handle "
                   "(seen {}/{}, from guest 0x{:08X})",
                   label, handle, g_lost_open_handles, kLostOpenHandleLimit,
                   static_cast<uint32_t>(ctx.lr));
    }
  }
  if (accept_closed_handle && status == 0xC0000008 &&
      g_closed_handle_repairs < kClosedHandleRepairLimit) {
    // A handle the title closed itself. Observed (logs/bfbc_147.log, REPORT.md E65): the
    // title closed 0xF8000248 twice and then set its position through that handle six
    // minutes later; the runtime answers STATUS_INVALID_HANDLE, the title's storage layer
    // reports a "Disc Read Error" for any failure here, and pressing OK ends the run.
    // On a real console the handle number is recycled by one of the many opens in between,
    // so the same call lands on a live handle and succeeds - the title's bug is always
    // absorbed. Accepting it is what the console's behaviour amounts to for this call; it is
    // deliberately limited to the one call that was observed, and counted, so any other
    // case still reaches the log as a line instead of being quietly swallowed.
    ++g_closed_handle_repairs;
    if (LooksLikeGuestPointer(io_status_block)) FillIoStatus(base, io_status_block, 0);
    ctx.r3.u64 = kStatusSuccess;
    BFBC_LOG_WARN("bfbc file: {} handle=0x{:08X} was already closed by the title "
                 "(STATUS_INVALID_HANDLE, information class {}); accepted as a recycled handle "
                 "would have been (repair {}/{}, from guest 0x{:08X})",
                 label, handle, ctx.r7.u32, g_closed_handle_repairs, kClosedHandleRepairLimit,
                 static_cast<uint32_t>(ctx.lr));
    return;
  }
  if (!report) {
    if (status != 0 && g_file_failures_logged < kFileFailureLogLimit) {
      ++g_file_failures_logged;
      BFBC_LOG_WARN("bfbc file: {} handle=0x{:08X} -> FAILED 0x{:08X} (from guest 0x{:08X})", label,
                   handle, status, static_cast<uint32_t>(ctx.lr));
    }
    return;
  }
  uint32_t information = 0;
  if (LooksLikeGuestPointer(io_status_block)) information = GuestLoadU32(base, io_status_block + 4);
  BFBC_LOG_WARN("bfbc file: {} handle=0x{:08X} -> 0x{:08X} information={}", label, handle, ctx.r3.u32,
               information);
}

// A directory entry as the kernel writes it (FILE_DIRECTORY_INFORMATION):
// FileNameLength at +60, FileName at +64 — refs/rexglue-src/src/system/xfile.cpp:90-100.
std::string GuestDirectoryEntryName(uint8_t* base, uint32_t information) {
  if (!LooksLikeGuestPointer(information)) return {};
  const uint32_t name_length = GuestLoadU32(base, information + 60);
  if (name_length == 0 || name_length > 512) return {};
  std::string name;
  for (uint32_t offset = 0; offset < name_length; ++offset) {
    const char ch = static_cast<char>(GuestHost(base, information + 64 + offset)[0]);
    name.push_back((ch >= 0x20 && ch < 0x7F) ? ch : '?');
  }
  return name;
}

BFBC_GUEST_FUNCTION(bfbc_NtOpenFile) {
  // NtOpenFile(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, SHARE_ACCESS,
  //            CREATE_OPTIONS)
  const uint32_t access = ctx.r4.u32, object_attributes = ctx.r5.u32, share = ctx.r7.u32;
  const uint32_t options = ctx.r8.u32, handle_out = ctx.r3.u32;
  const std::string path = GuestPathOf(base, object_attributes);
  {
    // The same section as NtCreateFile and NtClose, for the same reason: the number this call takes
    // and the record of who it belongs to cannot be separated from each other.
    std::lock_guard<std::recursive_mutex> section(g_file_handles_mutex);
    if (g_original_NtOpenFile) g_original_NtOpenFile(ctx, base);
    if (static_cast<int32_t>(ctx.r3.u32) >= 0 && LooksLikeGuestPointer(handle_out)) {
      NoteFileHandleCreated(GuestLoadU32(base, handle_out));
    }
  }
  if (!FileOpLogAllowed()) return;
  BFBC_LOG_WARN(
      "bfbc file: NtOpenFile {} access=0x{:08X} share=0x{:X} options=0x{:08X} -> 0x{:08X} "
      "handle=0x{:08X} (from guest 0x{:08X})",
      path.empty() ? "<path not decoded, OBJECT_ATTRIBUTES 0x…>" : path, access, share, options,
      ctx.r3.u32, LooksLikeGuestPointer(handle_out) ? GuestLoadU32(base, handle_out) : 0u,
      static_cast<uint32_t>(ctx.lr));
}

BFBC_GUEST_FUNCTION(bfbc_NtQueryDirectoryFile) {
  // NtQueryDirectoryFile(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK,
  //                      PFILE_DIRECTORY_INFORMATION, ULONG Length, PANSI_STRING Pattern,
  //                      ULONG RestartScan)
  const uint32_t handle = ctx.r3.u32, information = ctx.r8.u32, length = ctx.r9.u32;
  const uint32_t restart = ctx.r11.u32;
  const std::string pattern = GuestAnsiStringOf(base, ctx.r10.u32);
  if (g_original_NtQueryDirectoryFile) g_original_NtQueryDirectoryFile(ctx, base);
  if (!FileOpLogAllowed()) return;
  const uint32_t status = ctx.r3.u32;
  const std::string entry = GuestDirectoryEntryName(base, information);
  BFBC_LOG_WARN(
      "bfbc file: NtQueryDirectoryFile(handle=0x{:08X}, pattern='{}', restart={}, buffer={}) -> "
      "0x{:08X} entry '{}'",
      handle, pattern, restart, length, status,
      entry.empty() ? std::string("<none>") : entry);
}

BFBC_GUEST_FUNCTION(bfbc_NtQueryFullAttributesFile) {
  // NtQueryFullAttributesFile(POBJECT_ATTRIBUTES, PFILE_FULL_DIR_INFORMATION)
  const uint32_t object_attributes = ctx.r3.u32, information = ctx.r4.u32;
  const std::string path = GuestPathOf(base, object_attributes);
  if (g_original_NtQueryFullAttributesFile) g_original_NtQueryFullAttributesFile(ctx, base);
  if (!FileOpLogAllowed()) return;
  const std::string entry = GuestDirectoryEntryName(base, information);
  BFBC_LOG_WARN("bfbc file: NtQueryFullAttributesFile {} -> 0x{:08X} entry '{}' (from guest "
               "0x{:08X})",
               path.empty() ? "<path not decoded>" : path, ctx.r3.u32,
               entry.empty() ? std::string("<none>") : entry, static_cast<uint32_t>(ctx.lr));
}

BFBC_GUEST_FUNCTION(bfbc_NtQueryVolumeInformationFile) {
  // NtQueryVolumeInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FSINFO_CLASS)
  const uint32_t handle = ctx.r3.u32, information_class = ctx.r7.u32;
  if (g_original_NtQueryVolumeInformationFile) g_original_NtQueryVolumeInformationFile(ctx, base);
  if (!FileOpLogAllowed()) return;
  BFBC_LOG_WARN("bfbc file: NtQueryVolumeInformationFile(handle=0x{:08X}, class={}) -> 0x{:08X} "
               "(from guest 0x{:08X})",
               handle, information_class, ctx.r3.u32, static_cast<uint32_t>(ctx.lr));
}

BFBC_GUEST_FUNCTION(bfbc_NtDeviceIoControlFile) {
  // NtDeviceIoControlFile(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK,
  //                       ULONG IoControlCode, PVOID In, ULONG InLen, PVOID Out, ULONG OutLen)
  const uint32_t handle = ctx.r3.u32, io_control_code = ctx.r8.u32;
  const uint32_t input_length = ctx.r10.u32, output_length = ctx.r12.u32;
  if (g_original_NtDeviceIoControlFile) g_original_NtDeviceIoControlFile(ctx, base);
  if (!FileOpLogAllowed()) return;
  BFBC_LOG_WARN("bfbc file: NtDeviceIoControlFile(handle=0x{:08X}, ioctl=0x{:08X}, in={}, out={}) "
               "-> 0x{:08X} (from guest 0x{:08X})",
               handle, io_control_code, input_length, output_length, ctx.r3.u32,
               static_cast<uint32_t>(ctx.lr));
}

// --- The game volume is read-only, and the runtime forgets that -------------------
// The title's drive probe asks for GAME:\dvd-prb with GENERIC_WRITE and disposition 5
// (open and overwrite if needed, logs/bfbc_044.log:35). The runtime's VFS mounts the game
// root read-only and says so for a file that does not exist yet —
// "Attempted to open read-only file/dir for write: GAME:\dvd-prb -> 0xC0000022" —
// but that is the only case where it checks. Any other write-intent open of that volume
// would be answered by opening whatever host file happens to be there, so the title could
// be told "writable" for a file that exists and "read-only" for one that does not.
//
// Say the same thing everywhere: on the read-only game volume, an open that wants to write
// fails with the status the runtime already uses for it. Reads are untouched, because a
// DVD-only boot has to read its shipped config.zz and build_overlay-00.fbrb from the disc
// (see the disposition note below — an earlier version of this check got those two opens
// wrong and the title's behaviour did not change either way, logs/bfbc_039.log, 044.log).
constexpr uint32_t kStatusAccessDenied = 0xC0000022;
constexpr uint32_t kGenericWrite = 0x40000000u;
constexpr uint32_t kGenericAll = 0x10000000u;
constexpr uint32_t kFileWriteData = 0x2u;
constexpr uint32_t kFileAppendData = 0x4u;
constexpr uint32_t kFileWriteAttributes = 0x8u;
constexpr uint32_t kFileWriteEa = 0x10u;

// The disposition argument is the one the runtime casts to its own enum
// (refs/rexglue-src/include/rex/filesystem/entry.h:46-59): 0 supersede, 1 open, 2 create,
// 3 open_if, 4 overwrite, 5 overwrite_if. Only supersede, create, overwrite and
// overwrite_if ask for a write. Reading this as the Win32 values denied the title's plain
// read-only opens of GAME:\dist\xenon\config.zz and build_overlay-00.fbrb, which are
// disposition 1 = open with GENERIC_READ (logs/bfbc_044.log:32,36).
bool DispositionWrites(uint32_t disposition) {
  return disposition == 0 || disposition == 2 || disposition == 4 || disposition == 5;
}

bool WantsWrite(uint32_t desired_access, uint32_t disposition) {
  if (DispositionWrites(disposition)) return true;
  return (desired_access & (kGenericWrite | kGenericAll | kFileWriteData | kFileAppendData |
                            kFileWriteAttributes | kFileWriteEa)) != 0;
}

// The read-only mount is the game root: the runtime maps \Device\Harddisk0\Partition1 to
// game_data_root and points both `game:` and `d:` at it
// (refs/rexglue-src/src/system/runtime.cpp:294-354).
bool OnReadOnlyGameVolume(const std::string& path) {
  auto matches = [&path](const char* prefix) {
    for (size_t i = 0; prefix[i] != 0; ++i) {
      const char left = path[i], right = prefix[i];
      if (left == right) continue;
      if (right >= 'a' && right <= 'z' && left == right - 32) continue;
      if (right >= 'A' && right <= 'Z' && left == right + 32) continue;
      return false;
    }
    return true;
  };
  return path.size() >= 5 && (matches("GAME:") || matches("D:"));
}

// Let the runtime serve every create; only take over a file it could not create.
BFBC_GUEST_FUNCTION(bfbc_NtCreateFile) {
  // NtCreateFile(PHANDLE ResultHandle, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
  //              PLARGE_INTEGER AllocationSize, ULONG FileAttributes, ULONG ShareAccess,
  //              ULONG Disposition, ULONG CreateOptions, PVOID EaBuffer, ULONG EaLength)
  // Read every argument before the runtime implementation has had its turn.
  const uint32_t handle_out = ctx.r3.u32;
  const uint32_t desired_access = ctx.r4.u32;
  const uint32_t io_status_block = ctx.r6.u32;
  const uint32_t disposition = ctx.r10.u32;
  const uint32_t create_options = ctx.r11.u32;
  const std::string path = GuestPathOf(base, ctx.r5.u32);

  // This is the first place in the project that runs on a guest thread - the title opens files before
  // it does anything else - and the guard-page repair in the fault reporter needs a real guest thread
  // stack to check itself against, so it checks itself here, once. See RunStackGuardSelfTest.
  bfbc::RunStackGuardSelfTest("first NtCreateFile");

  if (OnReadOnlyGameVolume(path) && WantsWrite(desired_access, disposition)) {
    if (FileOpLogAllowed()) {
      BFBC_LOG_WARN(
          "bfbc file: NtCreateFile {} -> 0x{:08X} because the game volume is mounted read-only "
          "(access=0x{:08X} disposition={} options=0x{:08X}, from guest 0x{:08X})",
          path, kStatusAccessDenied, desired_access, disposition, create_options,
          static_cast<uint32_t>(ctx.lr));
    }
    if (LooksLikeGuestPointer(handle_out)) GuestStoreU32(base, handle_out, 0xFFFFFFFFu);
    SetIoStatus(base, io_status_block, kStatusAccessDenied, 0);
    ctx.r3.u64 = kStatusAccessDenied;
    return;
  }

  {
    // Held across the runtime call. A number the runtime hands out must not be reachable by another
    // guest thread's close before this open is recorded, and a close must not be decided against a
    // number this open is about to take - both sides take this one section (see the table above).
    std::lock_guard<std::recursive_mutex> section(g_file_handles_mutex);
    if (g_original_NtCreateFile) g_original_NtCreateFile(ctx, base);
    if (static_cast<int32_t>(ctx.r3.u32) >= 0) {
      // Record which thread the file belongs to: that is what makes a later close from a
      // different thread recognisable as stale (see the handle table above).
      if (LooksLikeGuestPointer(handle_out)) NoteFileHandleCreated(GuestLoadU32(base, handle_out));
    }
  }
  if (static_cast<int32_t>(ctx.r3.u32) >= 0) {
    if (FileOpLogAllowed()) {
      BFBC_LOG_WARN(
          "bfbc file: NtCreateFile {} access=0x{:08X} disposition={} options=0x{:08X} -> "
          "0x{:08X} action={} handle=0x{:08X} (from guest 0x{:08X})",
          path, desired_access, disposition, create_options, ctx.r3.u32,
          LooksLikeGuestPointer(io_status_block) ? GuestLoadU32(base, io_status_block + 4) : 0u,
          LooksLikeGuestPointer(handle_out) ? GuestLoadU32(base, handle_out) : 0u,
          static_cast<uint32_t>(ctx.lr));
    }
    return;
  }
  const uint32_t status = ctx.r3.u32;

  VirtualFile* taken = TakeVirtualFileSlot();
  if (!taken) {
    BFBC_LOG_WARN("bfbc compat: no free slot for a failed create (status 0x{:08X}, from guest 0x{:08X})",
                 status, static_cast<uint32_t>(ctx.lr));
    return;
  }
  taken->data.assign(kServedFileSize, kServedFill);
  if (LooksLikeGuestPointer(ctx.r3.u32)) GuestStoreU32(base, ctx.r3.u32, taken->handle);
  FillIoStatus(base, ctx.r6.u32, kFileOpened);
  BFBC_LOG_WARN(
      "bfbc compat: host create failed 0x{:08X} (object attributes 0x{:08X}, {}) — served as "
      "in-memory handle 0x{:08X} with {} bytes, reported as already existing (title asked for "
      "disposition {}, from guest 0x{:08X})",
      status, ctx.r5.u32, path.empty() ? "path not decoded" : path, taken->handle,
      kServedFileSize, disposition, static_cast<uint32_t>(ctx.lr));
  ctx.r3.u64 = kStatusSuccess;
}

BFBC_GUEST_FUNCTION(bfbc_NtWriteFile) {
  VirtualFile* file = FindVirtualFile(ctx.r3.u32);
  if (!file) {
    PassThroughFileCall("NtWriteFile", ctx, base, g_original_NtWriteFile, ctx.r7.u32);
    return;
  }
  // NtWriteFile(HANDLE, HANDLE Event, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK,
  //             PVOID Buffer, ULONG Length, PLARGE_INTEGER ByteOffset, PULONG Key)
  uint64_t offset = 0;
  if (ctx.r10.u32 != 0) offset = (static_cast<uint64_t>(GuestLoadU32(base, ctx.r10.u32)) << 32) |
                                 GuestLoadU32(base, ctx.r10.u32 + 4);
  const uint32_t length = ctx.r9.u32;
  if (ctx.r8.u32 != 0 && length != 0 && length <= 0x10000) {
    const uint8_t* source = GuestHost(base, ctx.r8.u32);
    const size_t end = static_cast<size_t>(offset) + length;
    if (file->data.size() < end) file->data.resize(end);
    std::memcpy(file->data.data() + static_cast<size_t>(offset), source, length);
  }
  FillIoStatus(base, ctx.r7.u32, length);
  BFBC_LOG_WARN("bfbc compat: probe write {} bytes at offset {} -> {} bytes stored (from guest "
               "0x{:08X})",
               length, offset, file->data.size(), static_cast<uint32_t>(ctx.lr));
  ctx.r3.u64 = kStatusSuccess;
}

BFBC_GUEST_FUNCTION(bfbc_NtReadFile) {
  VirtualFile* file = FindVirtualFile(ctx.r3.u32);
  if (!file) {
    PassThroughFileCall("NtReadFile", ctx, base, g_original_NtReadFile, ctx.r7.u32, true);
    return;
  }
  uint64_t offset = 0;
  if (ctx.r10.u32 != 0) offset = (static_cast<uint64_t>(GuestLoadU32(base, ctx.r10.u32)) << 32) |
                                 GuestLoadU32(base, ctx.r10.u32 + 4);
  const uint32_t requested = ctx.r9.u32;
  uint32_t served = 0;
  if (ctx.r8.u32 != 0 && offset < file->data.size()) {
    served = static_cast<uint32_t>(
        std::min<uint64_t>(requested, file->data.size() - static_cast<size_t>(offset)));
    if (served != 0)
      std::memcpy(GuestHost(base, ctx.r8.u32), file->data.data() + static_cast<size_t>(offset), served);
  }
  FillIoStatus(base, ctx.r7.u32, served);
  BFBC_LOG_WARN("bfbc compat: probe read at offset {} asked {} -> served {} of {} stored bytes ({})",
               offset, requested, served, file->data.size(),
               served == 0 ? std::string("nothing") : HeadOf(file->data, offset, served));
  ctx.r3.u64 = kStatusSuccess;
}

BFBC_GUEST_FUNCTION(bfbc_NtQueryInformationFile) {
  VirtualFile* file = FindVirtualFile(ctx.r3.u32);
  if (!file) {
    PassThroughFileCall("NtQueryInformationFile", ctx, base, g_original_NtQueryInformationFile,
                        ctx.r4.u32);
    return;
  }
  // NtQueryInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID Information, ULONG Length,
  //                        FILE_INFORMATION_CLASS Class)
  const uint32_t information = ctx.r5.u32;
  const uint32_t length = ctx.r6.u32;
  const uint32_t size = static_cast<uint32_t>(file->data.size());
  uint32_t needed = 0;
  switch (ctx.r7.u32) {
    case 4:  // FileBasicInformation: four times, then attributes.
      needed = 36;
      if (length >= needed) {
        for (uint32_t i = 0; i < 32; i += 8) GuestStoreU64(base, information + i, 0x01D0000000000000ull);
        GuestStoreU32(base, information + 32, 0x80);  // FILE_ATTRIBUTE_NORMAL
      }
      break;
    case 5:  // FileStandardInformation: allocation, end-of-file, links, flags.
      needed = 24;
      if (length >= needed) {
        GuestStoreU64(base, information + 0, size);
        GuestStoreU64(base, information + 8, size);
        GuestStoreU32(base, information + 16, 1);
        std::memset(GuestHost(base, information + 20), 0, 4);
      }
      break;
    case 20:  // FileEndOfFileInformation
      needed = 8;
      if (length >= needed) GuestStoreU64(base, information, size);
      break;
    default:
      BFBC_LOG_WARN("bfbc compat: probe NtQueryInformationFile(class {}) not emulated", ctx.r7.u32);
      ctx.r3.u64 = kStatusNotSupported;
      return;
  }
  if (length < needed) {
    ctx.r3.u64 = kStatusInfoLengthMismatch;
    BFBC_LOG_WARN("bfbc compat: probe NtQueryInformationFile(class {}) length {} is short of {} "
                 "(from guest 0x{:08X})",
                 ctx.r7.u32, length, needed, static_cast<uint32_t>(ctx.lr));
    return;
  }
  BFBC_LOG_WARN("bfbc compat: probe NtQueryInformationFile(class {}) length {} -> size {} bytes",
               ctx.r7.u32, length, size);
  FillIoStatus(base, ctx.r4.u32, 0);
  ctx.r3.u64 = kStatusSuccess;
}

BFBC_GUEST_FUNCTION(bfbc_NtSetInformationFile) {
  VirtualFile* file = FindVirtualFile(ctx.r3.u32);
  if (!file) {
    PassThroughFileCall("NtSetInformationFile", ctx, base, g_original_NtSetInformationFile,
                        ctx.r4.u32, false, true);
    return;
  }
  // The delete-on-close flag is what the probe sets here; in memory it has no meaning.
  BFBC_LOG_WARN("bfbc compat: probe NtSetInformationFile(class {}) accepted", ctx.r7.u32);
  FillIoStatus(base, ctx.r4.u32, 0);
  ctx.r3.u64 = kStatusSuccess;
}

BFBC_GUEST_FUNCTION(bfbc_NtCloseProbeHandle) {
  VirtualFile* file = FindVirtualFile(ctx.r3.u32);
  if (!file) {
    const uint32_t closing = ctx.r3.u32;
    const DWORD self = GetCurrentThreadId();
    const bool guard = HandleGuardEnabled();
    bool ignored = false;
    {
      // The decision and the close share one section, and the opens take the same section across the
      // runtime call that hands a number out. That is the whole point: a close must act on the state
      // its decision was made about (see the table above for the ordering this fixes).
      std::lock_guard<std::recursive_mutex> section(g_file_handles_mutex);
      const DWORD owner = FileHandleOwner(closing);
      const DWORD closer = owner == 0 ? LastCloserOfHandleLocked(closing) : 0;

      if (owner != 0 && owner != self) {
        ++g_foreign_closes_ignored;
        if (g_foreign_closes_ignored <= kForeignClosesIgnoredLimit) {
          if (guard) {
            BFBC_LOG_WARN("bfbc file: NtClose(0x{:08X}) arrived from thread 0x{:08X}, but that file "
                         "handle belongs to thread 0x{:08X}; XKernel handle tables are per-thread, so "
                         "this is a close left over from the number's previous occupant - ignoring it, "
                         "because the live file the number now stands for is not the one this caller "
                         "means (ignored {}/{}, from guest 0x{:08X})",
                         closing, self, owner, g_foreign_closes_ignored,
                         kForeignClosesIgnoredLimit, static_cast<uint32_t>(ctx.lr));
          } else {
            BFBC_LOG_WARN("bfbc file: NtClose(0x{:08X}) arrived from thread 0x{:08X}, but that file "
                         "handle belongs to thread 0x{:08X}; the ownership guard is disabled "
                         "(BFBC_HANDLE_GUARD=0), so the close is passed through - the control line for "
                         "the same case (seen {}/{}, from guest 0x{:08X})",
                         closing, self, owner, g_foreign_closes_ignored,
                         kForeignClosesIgnoredLimit, static_cast<uint32_t>(ctx.lr));
          }
        } else if (g_foreign_closes_ignored == kForeignClosesIgnoredLimit + 1) {
          BFBC_LOG_WARN("bfbc file: further cross-thread closes of live file handles are handled "
                       "without an individual line");
        }
        if (g_foreign_closes_ignored % 25 == 0) {
          // Outside the cap above, on its own cadence: the count stays measurable even when a test
          // script kills the process, and a per-incident line cap otherwise hides the real rate.
          BFBC_LOG_WARN("bfbc file: cross-thread file-handle closes so far: {}", g_foreign_closes_ignored);
        }
        ignored = guard;
      } else if (closer != 0 && closer != self) {
        // The number is not claimed right now, and that is the whole difficulty: the previous
        // occupant's owner closed it a moment ago, this caller is a different thread, and its close is
        // a leftover of that earlier file. Passed through, it either fails here or - if an open slips
        // in first, as in logs/bfbc_273.log line 5713 - it destroys a file another thread is using.
        // On a console this caller would be closing an object in its own table, so answering success
        // without touching this number is what the console's behaviour amounts to for this call.
        ++g_stale_closes_ignored;
        if (g_stale_closes_ignored <= kStaleCloseIgnoredLimit) {
          if (guard) {
            BFBC_LOG_WARN("bfbc file: NtClose(0x{:08X}) arrived from thread 0x{:08X}; this layer saw "
                         "that number closed by thread 0x{:08X}, which is the only use it had, so this "
                         "close belongs to the number's previous occupant and not to whatever holds the "
                         "number next - ignoring it (ignored {}/{}, from guest 0x{:08X})",
                         closing, self, closer, g_stale_closes_ignored, kStaleCloseIgnoredLimit,
                         static_cast<uint32_t>(ctx.lr));
          } else {
            BFBC_LOG_WARN("bfbc file: NtClose(0x{:08X}) arrived from thread 0x{:08X} for a number last "
                         "closed by thread 0x{:08X}; the ownership guard is disabled "
                         "(BFBC_HANDLE_GUARD=0), so the close is passed through - the control line for "
                         "the same case (seen {}/{}, from guest 0x{:08X})",
                         closing, self, closer, g_stale_closes_ignored, kStaleCloseIgnoredLimit,
                         static_cast<uint32_t>(ctx.lr));
          }
        } else if (g_stale_closes_ignored == kStaleCloseIgnoredLimit + 1) {
          BFBC_LOG_WARN("bfbc file: further closes of numbers already closed by their owner are handled "
                       "without an individual line");
        }
        if (g_stale_closes_ignored % 25 == 0) {
          BFBC_LOG_WARN("bfbc file: closes of already-closed file numbers so far: {}",
                       g_stale_closes_ignored);
        }
        ignored = guard;
      }

      if (!ignored) {
        PassThroughFileCall("NtClose", ctx, base, g_original_NtClose, 0);
        // With the guard off the mapping is kept, so the counts above keep measuring the pattern
        // instead of losing sight of it after the first pass-through close.
        if (guard && ctx.r3.u32 == 0) ForgetFileHandleLocked(closing);
      }
    }
    if (ignored) ctx.r3.u64 = kStatusSuccess;
    return;
  }
  // The buffer stays: the title dismounts the volume and opens the file again
  // afterwards, which is the whole point of the probe.
  BFBC_LOG_WARN("bfbc compat: probe handle 0x{:08X} closed, {} bytes kept", ctx.r3.u32,
               file->data.size());
  ctx.r3.u64 = kStatusSuccess;
}

// The keys APIs are deliberately not replaced: refs/rexglue-src/src/kernel/xboxkrnl/
// xboxkrnl_crypt.cpp:641-650 shows XeKeysConsolePrivateKeySign and
// XeKeysConsoleSignatureVerification are stubs that already return success, and this
// title never reaches them during startup. Guessing at them here would only hide what
// the runtime already decides.

// --- Frame rate, measured at the title's own frame boundary ------------------------
// Every question about 30 vs 60 fps needs a number, and neither the runtime nor this title
// prints one. The boundary itself is not in doubt: on Xbox 360 the GPU API is the `Vd*` set
// rather than D3D, and the title submits each frame through the kernel import - the
// decompiled code calls it at generated/default/bfbc_recomp.8.cpp:387 (`__imp__VdSwap`).
// Counting those calls measures the real frame rate and the real gaps between submissions
// without touching the GPU path at all.
//
// The wait calls are counted in the same one-second window because the useful question is
// not only how fast frames come out but what is holding them back. A title that sleeps or
// waits once per frame is pacing itself, and then the fix belongs to the title; a title that
// never waits is being paced by the emulated vblank (the runtime fires that on a timer whose
// rate comes from the video mode - refs/rexglue-src/src/graphics/graphics_system.cpp:148-170)
// or by its own cost. The two look completely different in these counters.
//
// Off unless BFBC_FPS=1. A line per second would otherwise change the shape of every log,
// and log shape is how the other measurements here are compared.
bool PerfProbeEnabled() {
  static const bool enabled = [] {
    char value[8] = {};
    if (GetEnvironmentVariableA("BFBC_FPS", value, static_cast<DWORD>(sizeof(value))) == 0) {
      return false;
    }
    return value[0] != '0';
  }();
  return enabled;
}

PPCFunc* g_original_VdSwap = nullptr;
PPCFunc* g_original_KeDelayExecutionThread = nullptr;
PPCFunc* g_original_KeWaitForSingleObject = nullptr;
PPCFunc* g_original_NtWaitForSingleObjectEx = nullptr;

int64_t PerfNowTicks() {
  LARGE_INTEGER now{};
  QueryPerformanceCounter(&now);
  return now.QuadPart;
}

int64_t PerfTicksToMs(int64_t ticks) {
  static const LARGE_INTEGER frequency = [] {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f;
  }();
  if (frequency.QuadPart == 0) return 0;
  return static_cast<int64_t>(static_cast<long double>(ticks) * 1000.0L /
                              static_cast<long double>(frequency.QuadPart));
}

struct PerfWindow {
  uint64_t frames = 0;
  int64_t gap_ms_min = -1;
  int64_t gap_ms_sum = 0;
  int64_t gap_ms_max = 0;
  uint64_t delay_calls = 0;
  uint64_t wait_single_calls = 0;
  uint64_t wait_multiple_calls = 0;
  // The same calls counted only on the thread that submits frames. A wait that happens 30
  // times a second on the frame thread is the frame limiter; the same call 3000 times a
  // second somewhere else is audio and IO and says nothing about frame rate. Without this
  // split the first measured run was unreadable: 520 waits and 3800 waits-ex a second, on a
  // title producing 31 frames a second.
  // Presenting the first frame and presenting the rest are done by different guest threads,
  // through the same instruction: the startup chain presents once (bfbc_recomp.7.cpp's pump
  // is created later), and after that only the graphics pump presents. Attributing waits to
  // whichever thread happened to swap first produced a confident-looking zero, so frames are
  // counted per thread and the wait counters follow the thread that presents the most.
  struct ThreadFrames {
    DWORD id = 0;
    uint64_t frames = 0;
  };
  std::array<ThreadFrames, 4> submitter_threads;
  uint64_t pump_waits_seen = 0;
  uint64_t pump_waits_rewritten = 0;
  DWORD frame_thread_id = 0;
  uint64_t delay_calls_on_frame_thread = 0;
  uint64_t wait_single_calls_on_frame_thread = 0;
  uint64_t wait_multiple_calls_on_frame_thread = 0;
  // What the title asked XKernel to sleep for, in milliseconds, for the relative intervals
  // it passes. A frame limiter holding 30 fps asks for something around 16 ms; a yield asks
  // for 1 ms or 0. Counting the calls without the intervals they carry cannot tell those
  // apart, and the first measured run had 100-160 of them a second with no way to read them.
  int64_t delay_sleep_ms_min = -1;
  int64_t delay_sleep_ms_max = -1;
  uint64_t delay_absolute_count = 0;
  // Whether the frame time is spent or waited. The runtime does not block in VdSwap - it
  // posts the swap to the GPU command processor (refs/rexglue-src/src/gpu/command_processor.cpp
  // :948-949) - so a title that presents 31 times a second without any guest wait in between
  // is either working or spinning on the emulator's ring buffer, and only measuring the host
  // cost tells those apart. swap_ms_* is host time spent inside the VdSwap call itself;
  // frame_cpu_ms_* is CPU time the presenting thread used between two presentations. If CPU
  // per frame is close to the gap between frames, the frame rate is a cost and no amount of
  // re-pacing will change it.
  int64_t swap_ms_min = -1;
  int64_t swap_ms_sum = 0;
  int64_t swap_ms_max = 0;
  int64_t frame_cpu_ms_min = -1;
  int64_t frame_cpu_ms_sum = 0;
  int64_t frame_cpu_ms_max = 0;
  uint64_t last_frame_cpu_100ns = 0;
  int64_t window_start_ticks = 0;
  int64_t last_frame_ticks = 0;
  // Which addresses submit frames. Two different addresses here would mean two frame loops
  // (for example one for gameplay and one for the menus), which changes what "make the game
  // 60 fps" even refers to.
  std::array<uint32_t, 4> submitters = {};
  uint32_t submitter_count = 0;
};
PerfWindow g_perf;
SRWLOCK g_perf_lock = SRWLOCK_INIT;

// Is this the thread that submits frames? Every wait is counted twice, once for the whole
// title and once only here, because the title-level number is meaningless on its own: the
// first measured run showed 500 waits and 3800 waits-ex a second while producing 31 frames a
// second, which is audio, input and IO mixed in with whatever the frame loop does.
bool OnFrameThread() {
  return g_perf.frame_thread_id != 0 && GetCurrentThreadId() == g_perf.frame_thread_id;
}

// Host CPU time this thread has used, in 100 ns units: comparing that against the wall time
// between two frames says whether a frame was worked on or waited for.
uint64_t ThisThreadCpu100Ns() {
  FILETIME creation = {};
  FILETIME exit = {};
  FILETIME kernel = {};
  FILETIME user = {};
  if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)) return 0;
  const uint64_t k = (static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
  const uint64_t u = (static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime;
  return k + u;
}

// The title's frame-rate settings, read once from a game that is already running.
//
// Reading the code (project/bfbc/generated/default/bfbc_recomp.63.cpp:33065-33260) shows the
// game registers these as named settings: a table of 24-byte descriptors at 0x82C77A78 holding
// {pointer to value, 0, pointer to name, 0, type id, 0}. One of those fields is the guest
// address 0x82001AB4 that the xenia-canary "60 FPS" patch writes 60.0 into, and the name the
// game gives it is what decides whether that patch is a supported option or a memory hack.
// The same function also computes 1/f1 into 0x82FE4180 (bfbc_recomp.127.cpp:3828-3869) which
// only one routine reads - sub_8228CB58 (bfbc_recomp.103.cpp:4069), which compares a
// *measured* frame time against it and counts how many frames were within tolerance: the game
// measures its own frame rate, which is why nothing outside the game paces it.
//
// Reading these here rather than from the file because the .xex on disk is compressed and
// these values are written by the game's own start-up code.
double FitsAsDouble(uint64_t bits) {
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

double FitsAsFloat(uint32_t bits) {
  float value = 0.0f;
  std::memcpy(&value, &bits, sizeof(value));
  return static_cast<double>(value);
}

std::string GuestCStringOf(uint8_t* base, uint32_t address) {
  if (!LooksLikeGuestPointer(address)) return {};
  std::string text;
  for (uint32_t offset = 0; offset < 64; ++offset) {
    const char character = static_cast<char>(GuestHost(base, address + offset)[0]);
    if (character == '\0') break;
    if (character < ' ' || character > '~') break;
    text.push_back(character);
  }
  return text;
}

void DumpFrameRateSettings(uint8_t* base) {
  auto u64_at = [base](uint32_t address) {
    return (static_cast<uint64_t>(GuestLoadU32(base, address)) << 32) |
           GuestLoadU32(base, address + 4);
  };

  // The addresses below come from the numbers the generator itself emitted, not from hand
  // arithmetic on `lis` immediates. The first version of this probe printed ASCII text where a
  // float was expected, because a page base worked out by hand was 0x200 away from the real
  // one. Where the title loads through a page register the generated code states the value it
  // actually holds (`lis r11,-32028` -> `ctx.r11.s64 = -2098987008`, which is 0x82E40000), so
  // 0x82E40000 - 8924 = 0x82E3DD24 is the slot the title really touches.

  // The category tags that every settings lookup in the title passes as its third argument
  // (sub_8244E320(manager, key, tag): bfbc_recomp.142.cpp:6215-6223, bfbc_recomp.7.cpp:6133).
  BFBC_LOG_WARN("bfbc settings: the setting categories are named \"{}\", \"{}\", \"{}\", \"{}\"",
               GuestCStringOf(base, 0x82EA5F14), GuestCStringOf(base, 0x82EA5F64),
               GuestCStringOf(base, 0x82EA5FA4), GuestCStringOf(base, 0x82EA5FF8));

  // The typed default-value table that sub_82B322A0 builds (bfbc_recomp.63.cpp:33069-33074),
  // around the entry whose value slot is the 0x82001AB4 that the xenia-canary 60 FPS patch
  // writes 60.0 into. This is what that patch actually changes, in the game's own terms.
  for (uint32_t index = 15; index <= 27; ++index) {
    const uint32_t descriptor = 0x82E77A78 + index * 24;
    const uint32_t value = GuestLoadU32(base, descriptor);
    if (!LooksLikeGuestPointer(value)) continue;
    BFBC_LOG_WARN(
        "bfbc settings: table entry {} points at guest 0x{:08X}, which holds raw 0x{:08X} ({}) "
        "under the category \"{}\" (type {})",
        index, value, GuestLoadU32(base, value), FitsAsFloat(GuestLoadU32(base, value)),
        GuestCStringOf(base, GuestLoadU32(base, descriptor + 8)),
        GuestLoadU32(base, descriptor + 16));
  }

  // What the region that patch writes into really contains.
  static const char kHexDigits[] = "0123456789ABCDEF";
  for (uint32_t row = 0; row < 4; ++row) {
    const uint32_t address = 0x82001A90 + row * 16;
    std::string hex;
    std::string text;
    for (uint32_t offset = 0; offset < 16; ++offset) {
      const uint8_t byte = GuestHost(base, address + offset)[0];
      hex.push_back(kHexDigits[byte >> 4]);
      hex.push_back(kHexDigits[byte & 0x0F]);
      hex.push_back(' ');
      text.push_back(byte >= 0x20 && byte < 0x7F ? static_cast<char>(byte) : '.');
    }
    BFBC_LOG_WARN("bfbc settings: the bytes at 0x{:08X} are {} | {} |", address, hex, text);
  }

  // The object the mode-setting path calls through, and the timer behind it: Timer::update
  // (sub_8248F668, bfbc_recomp.77.cpp:9747) reads the PPC time base through sub_8291F578
  // (`mftb`), and holds +8 accumulated ticks, +16 the delta in seconds, +24 the total in
  // seconds and +32 the tick-to-seconds scale. Naming the function in vtable slot 120 makes
  // the value that path uses readable in the generated code.
  const uint32_t timer = GuestLoadU32(base, 0x82E3DD24);
  const uint32_t vtable = LooksLikeGuestPointer(timer) ? GuestLoadU32(base, timer) : 0;
  BFBC_LOG_WARN(
      "bfbc settings: the frame timer object is at 0x{:08X} with vtable 0x{:08X}, and its "
      "getter (vtable slot 120) is guest 0x{:08X}",
      timer, vtable, LooksLikeGuestPointer(vtable) ? GuestLoadU32(base, vtable + 120) : 0);
  if (LooksLikeGuestPointer(timer)) {
    BFBC_LOG_WARN("bfbc settings: that timer holds {} accumulated ticks, delta {} s, total {} s, "
                 "scale {}",
                 u64_at(timer + 8), FitsAsDouble(u64_at(timer + 16)),
                 FitsAsDouble(u64_at(timer + 24)), FitsAsDouble(u64_at(timer + 32)));
  }

  // The float the mode path compares its measured frame rate against before it changes any
  // mode (bfbc_recomp.142.cpp:6257-6262: emitted base -2113798144 = 0x82020000, -23448), and
  // the frame-rate conformance monitor's own counters (bfbc_recomp.103.cpp:4069-4136).
  BFBC_LOG_WARN(
      "bfbc settings: the frame-rate threshold float at 0x8201A448 is {}; the monitor's frame "
      "count target at 0x82C246D8 is {}, its counter at 0x82C246DC is {}, its state at "
      "0x82C246E8 is {}",
      FitsAsFloat(GuestLoadU32(base, 0x8201A448)), GuestLoadU32(base, 0x82C246D8),
      GuestLoadU32(base, 0x82C246DC), GuestLoadU32(base, 0x82C246E8));
}

// The title keeps its own clock: Timer::update (sub_8248F668, bfbc_recomp.77.cpp:9747) reads
// the PPC time base (sub_8291F578 runs `mftb`) and scales the ticks into seconds. What that
// clock holds decides how far the simulation advances, so comparing it with wall time says
// whether this title runs in real seconds here - which is what decides whether a different
// frame rate would change how fast the game plays.
bool ReadTitleClock(uint8_t* base, double* total_seconds, double* delta_seconds,
                    double* tick_scale) {
  const uint32_t timer = GuestLoadU32(base, 0x82E3DD24);
  if (!LooksLikeGuestPointer(timer)) return false;
  auto u64_at = [base](uint32_t address) {
    return (static_cast<uint64_t>(GuestLoadU32(base, address)) << 32) |
           GuestLoadU32(base, address + 4);
  };
  *total_seconds = FitsAsDouble(u64_at(timer + 24));
  *delta_seconds = FitsAsDouble(u64_at(timer + 16));
  *tick_scale = FitsAsDouble(u64_at(timer + 32));
  return true;
}

bool g_frame_rate_settings_dumped = false;

BFBC_GUEST_FUNCTION(bfbc_VdSwap) {
  if (PerfProbeEnabled()) {
    if (!g_frame_rate_settings_dumped) {
      g_frame_rate_settings_dumped = true;
      DumpFrameRateSettings(base);
    }
    AcquireSRWLockExclusive(&g_perf_lock);
    const int64_t now = PerfNowTicks();
    if (g_perf.frames == 0) {
      g_perf.window_start_ticks = now;
      g_perf.last_frame_ticks = now;
    } else {
      const int64_t gap = PerfTicksToMs(now - g_perf.last_frame_ticks);
      if (g_perf.gap_ms_min < 0 || gap < g_perf.gap_ms_min) g_perf.gap_ms_min = gap;
      if (gap > g_perf.gap_ms_max) g_perf.gap_ms_max = gap;
      g_perf.gap_ms_sum += gap;
      g_perf.last_frame_ticks = now;
    }
    ++g_perf.frames;
    const DWORD this_thread = GetCurrentThreadId();
    for (auto& slot : g_perf.submitter_threads) {
      if (slot.id == this_thread) {
        ++slot.frames;
        break;
      }
      if (slot.id == 0) {
        slot.id = this_thread;
        slot.frames = 1;
        BFBC_LOG_WARN("bfbc perf: thread 0x{:08X} has started submitting frames", this_thread);
        break;
      }
    }

    const uint32_t submitter = static_cast<uint32_t>(ctx.lr);
    bool seen = false;
    for (uint32_t i = 0; i < g_perf.submitter_count; ++i) {
      if (g_perf.submitters[i] == submitter) {
        seen = true;
        break;
      }
    }
    if (!seen && g_perf.submitter_count < g_perf.submitters.size()) {
      g_perf.submitters[g_perf.submitter_count++] = submitter;
      BFBC_LOG_WARN("bfbc perf: frames are submitted from guest 0x{:08X}", submitter);
    }

    const int64_t elapsed_ms = PerfTicksToMs(now - g_perf.window_start_ticks);
    if (elapsed_ms >= 1000) {
      const int64_t frames = static_cast<int64_t>(g_perf.frames);
      const double fps = static_cast<double>(frames) * 1000.0 / static_cast<double>(elapsed_ms);
      uint64_t dominant_frames = 0;
      for (const auto& slot : g_perf.submitter_threads) {
        if (slot.frames > dominant_frames) {
          dominant_frames = slot.frames;
          g_perf.frame_thread_id = slot.id;
        }
      }
      BFBC_LOG_WARN(
          "bfbc perf: {} frames in {} ms = {:.1f} fps (gap between submissions: min {} ms, mean "
          "{} ms, max {} ms), most frames submitted by thread 0x{:08X}; this window: "
          "KeDelayExecutionThread {} ({} on the frame thread, asked to sleep {} ms to {} ms, {} "
          "absolute), KeWaitForSingleObject {} ({} on the frame thread), NtWaitForSingleObjectEx "
          "{} ({} on the frame thread); graphics-pump pacing waits {} ({} rewritten); inside the "
          "swap call itself {} ms (min {} mean {} max {}); the submitting thread used {} ms of "
          "CPU per frame (min {} mean {} max {})",
          frames, elapsed_ms, fps, g_perf.gap_ms_min, frames ? g_perf.gap_ms_sum / frames : 0,
          g_perf.gap_ms_max, g_perf.frame_thread_id, g_perf.delay_calls,
          g_perf.delay_calls_on_frame_thread, g_perf.delay_sleep_ms_min, g_perf.delay_sleep_ms_max,
          g_perf.delay_absolute_count, g_perf.wait_single_calls,
          g_perf.wait_single_calls_on_frame_thread, g_perf.wait_multiple_calls,
          g_perf.wait_multiple_calls_on_frame_thread, g_perf.pump_waits_seen,
          g_perf.pump_waits_rewritten, g_perf.swap_ms_sum, g_perf.swap_ms_min,
          frames ? g_perf.swap_ms_sum / frames : 0, g_perf.swap_ms_max, g_perf.frame_cpu_ms_sum,
          g_perf.frame_cpu_ms_min, frames ? g_perf.frame_cpu_ms_sum / frames : 0,
          g_perf.frame_cpu_ms_max);
      double clock_total_seconds = 0.0;
      double clock_delta_seconds = 0.0;
      double clock_tick_scale = 0.0;
      if (ReadTitleClock(base, &clock_total_seconds, &clock_delta_seconds, &clock_tick_scale)) {
        BFBC_LOG_WARN(
            "bfbc perf: the title's own clock: total {} s since it started, last step {} s, tick "
            "scale {}",
            clock_total_seconds, clock_delta_seconds, clock_tick_scale);
      }
      g_perf.frames = 0;
      g_perf.gap_ms_min = -1;
      g_perf.gap_ms_sum = 0;
      g_perf.gap_ms_max = 0;
      g_perf.swap_ms_min = -1;
      g_perf.swap_ms_sum = 0;
      g_perf.swap_ms_max = 0;
      g_perf.frame_cpu_ms_min = -1;
      g_perf.frame_cpu_ms_sum = 0;
      g_perf.frame_cpu_ms_max = 0;
      g_perf.delay_calls = 0;
      g_perf.delay_calls_on_frame_thread = 0;
      g_perf.delay_sleep_ms_min = -1;
      g_perf.delay_sleep_ms_max = -1;
      g_perf.delay_absolute_count = 0;
      g_perf.wait_single_calls = 0;
      g_perf.wait_single_calls_on_frame_thread = 0;
      g_perf.wait_multiple_calls = 0;
      g_perf.wait_multiple_calls_on_frame_thread = 0;
      g_perf.window_start_ticks = now;
    }
    ReleaseSRWLockExclusive(&g_perf_lock);
  }
  if (!g_original_VdSwap) return;
  if (!PerfProbeEnabled()) {
    g_original_VdSwap(ctx, base);
    return;
  }
  // Cost, not pacing. A frame that is *worked on* and a frame that is *waited for* look the
  // same from the outside (a gap between submissions) and ask for different fixes: one needs
  // the frame to be cheaper, the other needs the title to be asked to wait less. CPU time of
  // the thread that submits against wall time between submissions tells them apart, and the
  // time inside the swap call says how much of that is the emulator presenting.
  const bool submitting_thread = OnFrameThread();
  const uint64_t cpu_before = submitting_thread ? ThisThreadCpu100Ns() : 0;
  const int64_t enter_ticks = PerfNowTicks();
  g_original_VdSwap(ctx, base);
  const int64_t inside_swap_ms = PerfTicksToMs(PerfNowTicks() - enter_ticks);
  const uint64_t cpu_after = submitting_thread ? ThisThreadCpu100Ns() : 0;
  AcquireSRWLockExclusive(&g_perf_lock);
  if (g_perf.swap_ms_min < 0 || inside_swap_ms < g_perf.swap_ms_min) {
    g_perf.swap_ms_min = inside_swap_ms;
  }
  if (inside_swap_ms > g_perf.swap_ms_max) g_perf.swap_ms_max = inside_swap_ms;
  g_perf.swap_ms_sum += inside_swap_ms;
  if (submitting_thread) {
    if (g_perf.last_frame_cpu_100ns != 0) {
      const int64_t cpu_ms =
          static_cast<int64_t>((cpu_after - g_perf.last_frame_cpu_100ns) / 10000ull);
      if (g_perf.frame_cpu_ms_min < 0 || cpu_ms < g_perf.frame_cpu_ms_min) {
        g_perf.frame_cpu_ms_min = cpu_ms;
      }
      if (cpu_ms > g_perf.frame_cpu_ms_max) g_perf.frame_cpu_ms_max = cpu_ms;
      g_perf.frame_cpu_ms_sum += cpu_ms;
    }
    g_perf.last_frame_cpu_100ns = cpu_after;
  }
  ReleaseSRWLockExclusive(&g_perf_lock);
}

// XKernel takes the interval as a pointer to a LARGE_INTEGER in guest memory
// (refs/rexglue-src/src/kernel/xboxkrnl/xboxkrnl_threading.cpp:376 takes `mapped_u64
// interval_ptr`), and the register dumps from the first measured runs show that pointer in
// r5 with r6 zero. Guest memory is big-endian, which GuestLoadU32 already accounts for.
bool ReadGuestInterval100Ns(uint8_t* base, uint32_t address, int64_t* out) {
  if (!LooksLikeGuestPointer(address)) return false;
  const int32_t high = static_cast<int32_t>(GuestLoadU32(base, address));
  const uint32_t low = GuestLoadU32(base, address + 4);
  *out = (static_cast<int64_t>(high) << 32) | static_cast<int64_t>(low);
  return true;
}

uint32_t g_delay_argument_reports = 0;

BFBC_GUEST_FUNCTION(bfbc_KeDelayExecutionThread) {
  if (PerfProbeEnabled()) {
    int64_t interval_100ns = 0;
    const bool have_interval = ReadGuestInterval100Ns(base, ctx.r5.u32, &interval_100ns);

    AcquireSRWLockExclusive(&g_perf_lock);
    ++g_perf.delay_calls;
    if (OnFrameThread()) ++g_perf.delay_calls_on_frame_thread;
    if (have_interval) {
      if (interval_100ns < 0) {
        // Relative, in 100 ns units: -166666 is 16.6 ms, which is what a 60 Hz pause is.
        const int64_t ms = -interval_100ns / 10000;
        if (g_perf.delay_sleep_ms_min < 0 || ms < g_perf.delay_sleep_ms_min) {
          g_perf.delay_sleep_ms_min = ms;
        }
        if (ms > g_perf.delay_sleep_ms_max) g_perf.delay_sleep_ms_max = ms;
      } else {
        ++g_perf.delay_absolute_count;
      }
    }
    if (g_delay_argument_reports < 3) {
      ++g_delay_argument_reports;
      BFBC_LOG_WARN(
          "bfbc perf: KeDelayExecutionThread from guest 0x{:08X} with r3=0x{:08X} r4=0x{:08X} "
          "r5=0x{:08X} r6=0x{:08X}: interval {} of {} (raw {}, {})",
          static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32,
          have_interval ? (interval_100ns < 0 ? "relative" : "absolute") : "unreadable",
          have_interval ? (interval_100ns < 0 ? -interval_100ns / 10000 : interval_100ns / 10000)
                        : 0,
          interval_100ns, have_interval ? "the pointer at r5 is the interval"
                                        : "r5 is not guest memory, so this reading is invalid");
    }
    ReleaseSRWLockExclusive(&g_perf_lock);
  }
  if (g_original_KeDelayExecutionThread) g_original_KeDelayExecutionThread(ctx, base);
}

// The title's own frame cap. A graphics thread (guest sub_82176408) presents one frame per
// pass of a loop whose only wait is a KeWaitForSingleObject on its own event, with a
// relative timeout built a few instructions earlier - bfbc_recomp.7.cpp:106-116 and 162-174:
//
//   lis r11,-5                 -> ctx.r11.s64 = -327680, which is 0xFFFFFFFFFFFB0000
//   ori r11,r11,27680          -> r11 = 0xFFFFFFFFFFFB6C20 = -300000
//   std r11,80(r1)             -> the timeout, written to this thread's guest stack
//   mr r7,r27                  -> r7 = &that timeout, or 0 when this pass waits forever
//   bl KeWaitForSingleObject   -> return address 0x8217649C
//
// -300000 * 100 ns is exactly 30 ms, so the title presents about 33 times a second and measures
// at 31: that one immediate is the console's 30 fps lock, and it is the whole of it. Running
// with the emulated vblank turned into a 1 kHz tick (--vsync=false, now --gpu.vsync=false) and
// with the console video mode raised (--video_mode_refresh_rate=120, now
// --ui.video_mode_refresh_rate=120) - which the title really is told ("bfbc perf: the title is
// told the display is 1280x720 at 120 Hz") - both leave it at 31. Both were measured under the
// 0.10 names; the current names are given because a stale option name now stops startup rather
// than being ignored (docs:app/settings.md, and REPORT.md E89/E90).
//
// A recompile cannot take the machine-code patches published for this title - those
// instructions became C++ when the project was generated, so writing over them in guest
// memory does nothing. This one is different: the timeout is guest *data* at the instant of
// the call, so the interval can be changed here instead. The wait is recognised by the
// interval itself, which appears nowhere else in the title, so every other thread's waits
// are left alone, and each distinct call site that matches names itself in the log once.
// BFBC_PUMP_INTERVAL_MS asks for a different interval in milliseconds; unset leaves the
// title exactly as shipped.
constexpr int64_t kPumpInterval100Ns = -299904;

int64_t PumpInterval100NsOverride() {
  static const int64_t interval = [] {
    char value[16] = {};
    const DWORD length =
        GetEnvironmentVariableA("BFBC_PUMP_INTERVAL_MS", value, static_cast<DWORD>(sizeof(value)));
    if (length == 0 || length >= sizeof(value)) return static_cast<int64_t>(0);
    int64_t ms = 0;
    for (const char* text = value; *text != '\0'; ++text) {
      if (*text < '0' || *text > '9') return static_cast<int64_t>(0);
      ms = ms * 10 + (*text - '0');
    }
    return -ms * 10000;
  }();
  return interval;
}

// One line per distinct caller, so which waits were changed is knowable from the log.
std::array<uint32_t, 4> g_pump_rewrite_sites = {};
uint32_t g_pump_rewrite_sites_count = 0;

void ReportPumpRewriteOnce(uint32_t site, int64_t replacement_100ns) {
  for (uint32_t i = 0; i < g_pump_rewrite_sites_count; ++i) {
    if (g_pump_rewrite_sites[i] == site) return;
  }
  if (g_pump_rewrite_sites_count >= g_pump_rewrite_sites.size()) return;
  g_pump_rewrite_sites[g_pump_rewrite_sites_count++] = site;
  BFBC_LOG_WARN(
      "bfbc frame rate: the title asked to wait {} ms from guest 0x{:08X}; asking for {} ms "
      "instead",
      -kPumpInterval100Ns / 10000, site, -replacement_100ns / 10000);
}

BFBC_GUEST_FUNCTION(bfbc_KeWaitForSingleObject) {
  // Recognising the pacing wait is done whether or not anything is asked to change, so that
  // a plain run already shows how often the title waits on its own frame interval.
  const int64_t replacement = PumpInterval100NsOverride();
  {
    int64_t asked = 0;
    if (ReadGuestInterval100Ns(base, ctx.r7.u32, &asked) && asked == kPumpInterval100Ns) {
      AcquireSRWLockExclusive(&g_perf_lock);
      ++g_perf.pump_waits_seen;
      ReleaseSRWLockExclusive(&g_perf_lock);
      if (replacement != 0) {
        GuestStoreU64(base, ctx.r7.u32, static_cast<uint64_t>(replacement));
        ReportPumpRewriteOnce(static_cast<uint32_t>(ctx.lr), replacement);
        AcquireSRWLockExclusive(&g_perf_lock);
        ++g_perf.pump_waits_rewritten;
        ReleaseSRWLockExclusive(&g_perf_lock);
      }
    }
  }
  if (PerfProbeEnabled()) {
    AcquireSRWLockExclusive(&g_perf_lock);
    ++g_perf.wait_single_calls;
    if (OnFrameThread()) ++g_perf.wait_single_calls_on_frame_thread;
    ReleaseSRWLockExclusive(&g_perf_lock);
  }
  if (g_original_KeWaitForSingleObject) g_original_KeWaitForSingleObject(ctx, base);
}

BFBC_GUEST_FUNCTION(bfbc_NtWaitForSingleObjectEx) {
  if (PerfProbeEnabled()) {
    AcquireSRWLockExclusive(&g_perf_lock);
    ++g_perf.wait_multiple_calls;
    if (OnFrameThread()) ++g_perf.wait_multiple_calls_on_frame_thread;
    ReleaseSRWLockExclusive(&g_perf_lock);
  }
  if (g_original_NtWaitForSingleObjectEx) g_original_NtWaitForSingleObjectEx(ctx, base);
}

// What the title is told about the display, named once and again whenever it changes. This
// is the only way to know that a display setting reached the *game* rather than only the
// process: the emulated vblank rate is derived from this same value
// (refs/rexglue-src/src/graphics/graphics_system.cpp:153-158), and offset 20 of the struct
// the title reads here is refresh_rate (refs/rexglue-src/include/rex/system/xvideo.h:24-35).
// A setting that changes the number the game sees is a lever the game can act on; one that
// does not is decoration.
PPCFunc* g_original_VdQueryVideoMode = nullptr;
uint32_t g_reported_refresh_bits = 0;

BFBC_GUEST_FUNCTION(bfbc_VdQueryVideoMode) {
  if (g_original_VdQueryVideoMode) g_original_VdQueryVideoMode(ctx, base);
  if (PerfProbeEnabled()) {
    const uint32_t mode = ctx.r3.u32;
    if (LooksLikeGuestPointer(mode)) {
      const uint32_t width = GuestLoadU32(base, mode);
      const uint32_t height = GuestLoadU32(base, mode + 4);
      const uint32_t bits = GuestLoadU32(base, mode + 20);
      if (bits != g_reported_refresh_bits) {
        g_reported_refresh_bits = bits;
        float hertz = 0.0f;
        std::memcpy(&hertz, &bits, sizeof(hertz));
        BFBC_LOG_WARN("bfbc perf: the title is told the display is {}x{} at {} Hz", width, height,
                     hertz);
      }
    }
  }
}

struct ImportPatch {
  // Name exactly as it appears in this executable's import table (the SDK names its
  // host entry points `__imp__<guest import name>`, verified with dumpbin /imports).
  const char* import_name;
  PPCFunc* replacement;
  // Receives the runtime implementation that was replaced, so a shim can still call
  // through to it. May be null.
  PPCFunc** original_out;
};

constexpr ImportPatch kPatches[] = {
    {"__imp__IoDismountVolumeByFileHandle", &bfbc_IoDismountVolumeByFileHandle, nullptr},
    {"__imp__DbgBreakPoint", &bfbc_DbgBreakPoint, nullptr},
    {"__imp__KeBugCheck", &bfbc_KeBugCheck, &g_original_KeBugCheck},
    {"__imp__KeBugCheckEx", &bfbc_KeBugCheckEx, &g_original_KeBugCheckEx},
    {"__imp__KeInitializeEvent", &bfbc_KeInitializeEvent, &g_original_KeInitializeEvent},
    {"__imp__KeSetEvent", &bfbc_KeSetEvent, &g_original_KeSetEvent},
    // The disc probe's file round trip (see the note above the hooks). The guest
    // imports these as plain `NtCreateFile` etc.; this executable's import names carry
    // the `__imp__` prefix (dumpbin /imports), which is what these strings are.
    {"__imp__NtCreateFile", &bfbc_NtCreateFile, &g_original_NtCreateFile},
    {"__imp__NtWriteFile", &bfbc_NtWriteFile, &g_original_NtWriteFile},
    {"__imp__NtReadFile", &bfbc_NtReadFile, &g_original_NtReadFile},
    {"__imp__NtQueryInformationFile", &bfbc_NtQueryInformationFile, &g_original_NtQueryInformationFile},
    {"__imp__NtSetInformationFile", &bfbc_NtSetInformationFile, &g_original_NtSetInformationFile},
    {"__imp__NtClose", &bfbc_NtCloseProbeHandle, &g_original_NtClose},
    // Pass-through observation of the file-discovery APIs the runtime does not trace
    // (see the note above these hooks). Nothing here changes behaviour.
    {"__imp__NtOpenFile", &bfbc_NtOpenFile, &g_original_NtOpenFile},
    {"__imp__NtQueryDirectoryFile", &bfbc_NtQueryDirectoryFile, &g_original_NtQueryDirectoryFile},
    {"__imp__NtQueryFullAttributesFile", &bfbc_NtQueryFullAttributesFile, &g_original_NtQueryFullAttributesFile},
    {"__imp__NtQueryVolumeInformationFile", &bfbc_NtQueryVolumeInformationFile, &g_original_NtQueryVolumeInformationFile},
    {"__imp__NtDeviceIoControlFile", &bfbc_NtDeviceIoControlFile, &g_original_NtDeviceIoControlFile},
    // Frame-rate measurement (see the note above the perf window). These only count; every
    // call still goes through to the runtime's own implementation.
    {"__imp__VdSwap", &bfbc_VdSwap, &g_original_VdSwap},
    {"__imp__KeDelayExecutionThread", &bfbc_KeDelayExecutionThread, &g_original_KeDelayExecutionThread},
    {"__imp__KeWaitForSingleObject", &bfbc_KeWaitForSingleObject, &g_original_KeWaitForSingleObject},
    {"__imp__NtWaitForSingleObjectEx", &bfbc_NtWaitForSingleObjectEx, &g_original_NtWaitForSingleObjectEx},
    {"__imp__VdQueryVideoMode", &bfbc_VdQueryVideoMode, &g_original_VdQueryVideoMode},
};

// One walk over this executable's import table, used both to redirect a named import and
// to watch every import. The names are the SDK names (`__imp__X`, verified with
// dumpbin /imports); `slot` is the address the generated code loads its call target from.
// `module_name` is the library that provides the entry point, which is how the watch
// limits itself to the host kernel instead of the C runtime.
template <class Callback>
void ForEachImportSlot(Callback&& callback) {
  const auto* self = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
  if (!self) return;

  const auto* dos_header = reinterpret_cast<const IMAGE_DOS_HEADER*>(self);
  if (dos_header->e_magic != IMAGE_DOS_SIGNATURE) return;
  const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(self + dos_header->e_lfanew);
  if (nt_headers->Signature != IMAGE_NT_SIGNATURE) return;

  const auto& import_directory =
      nt_headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (import_directory.VirtualAddress == 0 || import_directory.Size == 0) return;

  for (const auto* descriptor =
           reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(self + import_directory.VirtualAddress);
       descriptor->Name != 0; ++descriptor) {
    const char* module_name = "";
    if (descriptor->Name) {
      if (const auto* name = reinterpret_cast<const char*>(self + descriptor->Name)) module_name = name;
    }
    // Found imports would leave the Import Name Table empty, and then the slots we
    // rewrite are the very array being walked. This executable is not bound.
    if (descriptor->OriginalFirstThunk == 0) continue;
    const auto* names =
        reinterpret_cast<const IMAGE_THUNK_DATA*>(self + descriptor->OriginalFirstThunk);
    auto** slots = reinterpret_cast<PPCFunc**>(const_cast<uint8_t*>(self) + descriptor->FirstThunk);

    for (; names->u1.AddressOfData != 0; ++names, ++slots) {
      if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
      const auto* import_by_name =
          reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(self + names->u1.AddressOfData);
      callback(module_name, import_by_name->Name, slots);
    }
  }
}

bool PatchImportSlot(const char* import_name, PPCFunc* replacement, PPCFunc** original_out) {
  bool found = false;
  ForEachImportSlot([&](const char*, const char* name, PPCFunc** slot) {
    if (found || std::strcmp(name, import_name) != 0) return;
    found = true;
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(PPCFunc*), PAGE_READWRITE, &old_protect)) return;
    if (original_out) *original_out = *slot;  // the runtime implementation we replaced
    *slot = replacement;
    VirtualProtect(slot, sizeof(PPCFunc*), old_protect, &old_protect);
  });
  return found;
}

// --- Watching every host entry point the title imports ------------------------------
// The title never says why it stops: DbgPrint and XamDbgPrint are implemented by the
// runtime and log at info (refs/rexglue-src/src/kernel/xboxkrnl/xboxkrnl_strings.cpp:32-77),
// and no such line appears in any run. What the title does say is which kernel entry
// points it reaches. So every import that is not handled above gets a pass-through that
// names itself the first time it is called. The log then ends with the list of things the
// game asked for, in order, and the entry just before its own KeBugCheck line is what it
// was doing when it decided to leave.
//
// A function pointer cannot carry the identity of the import it stands in for, so the
// identity is the index of the trampoline: WatchThunk<N> is compiled once per N and passes
// that N to the table. This is only an observation layer — it calls the runtime's own
// implementation and returns what that returned.
constexpr int kWatchPool = 512;

struct WatchSlot {
  const char* name = nullptr;  // points into this executable's import names
  PPCFunc* original = nullptr;
  bool logged = false;
};

WatchSlot g_watch_slots[kWatchPool] = {};

// Which imports are worth explaining with a guest call chain. Matched by name rather than
// by table index: the indices come from the executable's import list and shift whenever
// anything else in that list moves, while the name is what the log prints and what it means.
bool WantsCallChain(const char* name) {
  static constexpr const char* kNames[] = {
      // Reaching this import is how the title reports a disc/file read error: the user sees
      // a dialog and the session ends. Four sessions showed it (logs/bfbc_141, _146, _147,
      // _149), all of them in the middle of reading GAME:\dist\xenon\async\ondemand_sounds-00.fbrb.
      // The call site printed in the log is always 0x8291F520, and that is a two-instruction
      // wrapper (generated as sub_8291F510: it sets ctx.lr to 0x8291F520 and tail-calls the
      // import), so the log names the wrapper and never the game code that decided - and in
      // three of those four sessions the file-operation log budget had run out two lines
      // earlier, so nothing that led to it was recorded at all.
      "XamShowDirtyDiscErrorUI",
  };
  for (const char* needle : kNames) {
    if (std::strstr(name, needle) != nullptr) return true;
  }
  return false;
}

void WatchByIndex(int index, PPCContext& ctx, uint8_t* base) {
  if (index < 0 || index >= kWatchPool) return;
  WatchSlot& slot = g_watch_slots[index];
  if (!slot.original) return;
  if (!slot.logged) {
    slot.logged = true;
    BFBC_LOG_WARN("bfbc import: {} called from guest 0x{:08X} (r3=0x{:08X} r4=0x{:08X} r5=0x{:08X})",
                 slot.name ? slot.name : "?", static_cast<uint32_t>(ctx.lr), ctx.r3.u32, ctx.r4.u32,
                 ctx.r5.u32);
    // Before the call, while the frames that matter are still there.
    if (slot.name && WantsCallChain(slot.name)) {
      bfbc::LogGuestCallChain("disc-error");
    }
    slot.original(ctx, base);
    // What the call answered: several of these decide whether the title keeps starting up,
    // and the log line for the call alone does not say whether it succeeded. If the call
    // never returns there is no second line, which is itself the answer.
    BFBC_LOG_WARN("bfbc import: {} -> r3=0x{:08X}", slot.name ? slot.name : "?", ctx.r3.u32);
    return;
  }
  slot.original(ctx, base);
}

template <int Index>
void WatchThunk(PPCContext& ctx, uint8_t* base) {
  WatchByIndex(Index, ctx, base);
}

template <std::size_t... Index>
constexpr auto MakeWatchTable(std::index_sequence<Index...>) {
  return std::array<PPCFunc*, sizeof...(Index)>{(&WatchThunk<static_cast<int>(Index)>)...};
}

PPCFunc* const* WatchTable() {
  static constexpr auto table = MakeWatchTable(std::make_index_sequence<kWatchPool>{});
  return table.data();
}

// Only slots that currently hold code inside the host kernel may be wrapped. Two things
// would otherwise go wrong: an import can name a variable rather than a function (the
// runtime patches those in guest memory itself), and this executable's import table also
// holds the C runtime and system entry points the generated code itself uses, which take
// host arguments, not (PPCContext&, uint8_t*). Every guest import is exported by the SDK as
// `__imp__X`, so the SDK's own modules are the right boundary; the executable-page test
// keeps the variable imports out.
//
// In 0.10 that boundary was one module, rexruntime.dll. 0.11 split the runtime into
// rexbase/rexppc/rexkernel/rexapp/rexfilesystem/rexgpu/rexgpu-xenos-*/rexxam/rexxbdm/rexui/
// rexhid/rexapu plus the SDL and Tracy DLLs, and a guest entry point can now live in any of
// the rex* ones, so the test is "any loaded module whose file name starts with rex".
struct HostModuleRange {
  uint8_t* base = nullptr;
  size_t size = 0;
};

HostModuleRange g_host_modules[32] = {};
int g_host_module_count = -1;  // -1 until the module list has been read once

bool InHostKernelImage(const void* address) {
  if (g_host_module_count < 0) {
    g_host_module_count = 0;
    HMODULE modules[128] = {};
    DWORD needed = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), modules, sizeof(modules), &needed)) {
      DWORD count = needed / sizeof(HMODULE);
      if (count > 128) count = 128;
      for (DWORD i = 0; i < count && g_host_module_count < 32; ++i) {
        wchar_t path[MAX_PATH] = {};
        if (!K32GetModuleFileNameExW(GetCurrentProcess(), modules[i], path, MAX_PATH)) continue;
        const wchar_t* separator = wcsrchr(path, L'\\');
        const wchar_t* file_name = separator ? separator + 1 : path;
        if (_wcsnicmp(file_name, L"rex", 3) != 0) continue;  // not bfbc.exe, not SDL3.dll
        const auto* module = reinterpret_cast<const uint8_t*>(modules[i]);
        const auto* dos_header = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
        if (dos_header->e_magic != IMAGE_DOS_SIGNATURE) continue;
        const auto* nt_headers =
            reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos_header->e_lfanew);
        if (nt_headers->Signature != IMAGE_NT_SIGNATURE) continue;
        g_host_modules[g_host_module_count].base = const_cast<uint8_t*>(module);
        g_host_modules[g_host_module_count].size = nt_headers->OptionalHeader.SizeOfImage;
        ++g_host_module_count;
      }
    }
  }
  const auto* start = static_cast<const uint8_t*>(address);
  bool inside = false;
  for (int i = 0; i < g_host_module_count; ++i) {
    if (start >= g_host_modules[i].base && start < g_host_modules[i].base + g_host_modules[i].size) {
      inside = true;
      break;
    }
  }
  if (!inside) return false;

  MEMORY_BASIC_INFORMATION information = {};
  if (!VirtualQuery(address, &information, sizeof(information))) return false;
  if (information.Type != MEM_IMAGE) return false;
  // PAGE_EXECUTE, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_WRITECOPY.
  constexpr DWORD kExecuteBits = 0xF0;
  return (information.Protect & kExecuteBits) != 0;
}

bool IsAlreadyPatched(const char* name) {
  for (const auto& patch : kPatches) {
    if (std::strcmp(patch.import_name, name) == 0) return true;
  }
  return false;
}

// The runtime's exports divide into the host-side SDK (plain C++ names, called with host
// arguments from this executable's own code) and the guest kernel entry points, and the
// latter are the only ones that take (PPCContext&, uint8_t*). They are recognisable: the
// SDK names every guest import `__imp__<guest name>` (dumpbin /imports, and the names in
// generated/default/bfbc_funcs.h). Wrapping anything else replaces a host call with a
// guest-ABI call and faults — that is what the first version of this watch did, at
// `?Get@ThreadState@runtime@rex@@SAPEAV123@XZ`. Which module holds the guest entry points is
// a property of the runtime version: in 0.10 they were all in rexruntime.dll, and 0.11 splits
// the runtime into rexbase/rexppc/rexkernel/... modules (see InHostKernelImage). That is why
// the layer names the module it wrapped and the run prints a count per module: the log says
// where the slots actually were, so a change in the runtime's layout shows up as a changed
// count instead of as a silent loss of coverage.
constexpr char kGuestImportPrefix[] = "__imp__";

bool IsGuestImportName(const char* name) {
  return std::strncmp(name, kGuestImportPrefix, sizeof(kGuestImportPrefix) - 1) == 0;
}

struct WatchedModule {
  const char* module = nullptr;
  int total = 0;
  int wrapped = 0;
};

WatchedModule g_watched_modules[8] = {};

WatchedModule& ModuleCounter(const char* module) {
  for (auto& entry : g_watched_modules) {
    if (!entry.module) {
      entry.module = module;
      return entry;
    }
    if (std::strcmp(entry.module, module) == 0) return entry;
  }
  return g_watched_modules[0];
}

int InstallImportWatch() {
  PPCFunc* const* table = WatchTable();
  int watched = 0;
  ForEachImportSlot([&](const char* module_name, const char* name, PPCFunc** slot) {
    WatchedModule& counter = ModuleCounter(module_name);
    ++counter.total;
    if (watched >= kWatchPool) return;
    if (!IsGuestImportName(name)) return;
    if (IsAlreadyPatched(name)) return;
    // The two-step cast is deliberate: a slot holds a function pointer and InHostKernelImage asks about
    // an address. Converting between the two implicitly is a Microsoft extension (clang's -Wmicrosoft-cast),
    // and on x64 Windows the value is the address either way.
    if (!InHostKernelImage(reinterpret_cast<const void*>(
            reinterpret_cast<uintptr_t>(*slot))))
      return;
    g_watch_slots[watched] = WatchSlot{name, *slot, false};
    DWORD old_protect = 0;
    if (!VirtualProtect(slot, sizeof(PPCFunc*), PAGE_READWRITE, &old_protect)) return;
    *slot = table[watched];
    VirtualProtect(slot, sizeof(PPCFunc*), old_protect, &old_protect);
    ++counter.wrapped;
    ++watched;
  });
  for (const auto& entry : g_watched_modules) {
    if (!entry.module) break;
    BFBC_LOG_WARN("bfbc compat: import table {} has {} entries, {} wrapped", entry.module,
                 entry.total, entry.wrapped);
  }
  return watched;
}

}  // namespace

namespace bfbc {

int InstallCompatHooks() {
  int installed = 0;
  for (const auto& patch : kPatches) {
    if (PatchImportSlot(patch.import_name, patch.replacement, patch.original_out)) {
      ++installed;
      BFBC_LOG_WARN("bfbc compat: import {} redirected", patch.import_name);
    } else {
      BFBC_LOG_WARN("bfbc compat: import {} not found in this executable, not patched",
                   patch.import_name);
    }
  }
  // Then the observation layer over everything else the title imports.
  const int watched = InstallImportWatch();
  BFBC_LOG_WARN("bfbc compat: {} imports watching (one log line each, first call only)", watched);
  return installed;
}

}  // namespace bfbc
