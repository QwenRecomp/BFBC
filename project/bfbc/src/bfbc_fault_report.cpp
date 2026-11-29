// See bfbc_fault_report.h. This reports host-side faults into the runtime log, which
// is the only way to see them on a machine with no debugger installed.

#include "bfbc_fault_report.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>

// SDK 0.11 layout: guest address space, heaps and the protection flags this file reads are all
// in rex/kernel/heap.h (the old memory::Memory is kernel::GuestAddressSpace), the guest thread
// state is rex::kernel::ThreadState, and the log macros come from the category registry.
#include <rex/kernel/heap.h>
#include <rex/kernel/thread_state.h>
#include <rex/logging/log_category.h>
#include <rex/platform/exception_handler.h>
#include <rex/ppc/context.h>
#include <rex/ppc/seh.h>  // rex::SEHException, for the terminate handler's report

#include "bfbc_log.h"

namespace {

constexpr uint32_t kInterestingCodes[] = {
    0x80000003,  // STATUS_BREAKPOINT - a breakpoint/trap reached without a debugger
    0x80000004,  // STATUS_SINGLE_STEP
    0xC0000005,  // STATUS_ACCESS_VIOLATION
    0xC0000006,  // STATUS_IN_PAGE_ERROR
    0xC000001D,  // STATUS_ILLEGAL_INSTRUCTION
    0xC0000094,  // STATUS_INTEGER_DIVIDE_BY_ZERO
    0xC000008E,  // STATUS_FLOAT_DIVIDE_BY_ZERO
    0xC00000FD,  // STATUS_STACK_OVERFLOW
    0xC0000409,  // STATUS_STACK_BUFFER_OVERRUN - used by __fastfail / fail-fast
};

bool IsInteresting(uint32_t code) {
  for (uint32_t interesting : kInterestingCodes) {
    if (code == interesting) return true;
  }
  return false;
}

// Turn a host address into `module+offset(nearby export)`. rexruntime.dll has no
// symbols shipped, but its export table is enough to name the function that a fault
// or a return address falls into.
void DescribeAddress(const void* address, char* out, size_t out_size) {
  out[0] = '\0';
  if (!address) {
    std::snprintf(out, out_size, "(null)");
    return;
  }

  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(address), &module) ||
      !module) {
    std::snprintf(out, out_size, "%p (outside any loaded module)", address);
    return;
  }

  const auto* base = reinterpret_cast<const uint8_t*>(module);
  wchar_t module_path[MAX_PATH] = {};
  GetModuleFileNameW(module, module_path, MAX_PATH);
  char module_name[MAX_PATH] = {};
  WideCharToMultiByte(CP_UTF8, 0, module_path, -1, module_name, sizeof(module_name), nullptr, nullptr);

  const auto* dos_header = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos_header->e_lfanew);
  const uint64_t offset =
      static_cast<uint64_t>(static_cast<uintptr_t>(static_cast<const uint8_t*>(address) - base));

  const char* nearest_name = nullptr;
  uint32_t nearest_rva = 0;
  const auto& export_directory =
      nt_headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
  if (export_directory.VirtualAddress != 0) {
    const auto* exports =
        reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + export_directory.VirtualAddress);
    const auto* rvas = reinterpret_cast<const uint32_t*>(base + exports->AddressOfFunctions);
    const auto* names = reinterpret_cast<const uint32_t*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const uint16_t*>(base + exports->AddressOfNameOrdinals);
    for (uint32_t i = 0; i < exports->NumberOfNames; ++i) {
      const uint32_t rva = rvas[ordinals[i]];
      if (rva <= offset && (!nearest_name || rva > nearest_rva)) {
        nearest_rva = rva;
        nearest_name = reinterpret_cast<const char*>(base + names[i]);
      }
    }
  }

  if (nearest_name) {
    std::snprintf(out, out_size, "%s!0x%llX (export %s +0x%llX)", module_name,
                  static_cast<unsigned long long>(offset), nearest_name,
                  static_cast<unsigned long long>(offset - nearest_rva));
  } else {
    std::snprintf(out, out_size, "%s!0x%llX", module_name, static_cast<unsigned long long>(offset));
  }
}

// What to do with one occurrence of a repeated fault. A guest loop that keeps faulting would
// otherwise bury the log, but a bare cap also hides how often the same fault repeats - and a log
// that stops after the fifth report reads as if the process died there, when it often did not.
enum class FaultReport { kFull, kCount, kSilent };

int ShouldReport(uint64_t key, FaultReport* action) {
  constexpr int kSlotCount = 16;
  constexpr int kFullReports = 5;
  static uint64_t keys[kSlotCount] = {};
  static int totals[kSlotCount] = {};
  for (int i = 0; i < kSlotCount; ++i) {
    if (keys[i] != key) continue;
    ++totals[i];
    if (totals[i] <= kFullReports) {
      *action = FaultReport::kFull;
    } else if (totals[i] % 25 == 0) {
      *action = FaultReport::kCount;
    } else {
      *action = FaultReport::kSilent;
    }
    return totals[i];
  }
  for (int i = 0; i < kSlotCount; ++i) {
    if (keys[i] == 0) {
      keys[i] = key;
      totals[i] = 1;
      *action = FaultReport::kFull;
      return 1;
    }
  }
  *action = FaultReport::kFull;
  return 1;
}

// The memory around a faulting address. "Read at 0x…" on its own does not say whether the address
// is unmanaged, reserved but not committed, or just outside a region that is really there - and
// those three have completely different causes.
void LogFaultAddressGeometry(const EXCEPTION_RECORD* record) {
  const uint64_t at = static_cast<uint64_t>(record->ExceptionInformation[1]);
  const uint64_t op_kind = static_cast<uint64_t>(record->ExceptionInformation[0]);
  const char* op = op_kind == 1 ? "write" : (op_kind == 8 ? "execute" : "read");
  MEMORY_BASIC_INFORMATION info = {};
  if (!VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info))) {
    BFBC_LOG_WARN("bfbc fault: memory: VirtualQuery(host 0x{:X}) failed, error {}", at,
                 GetLastError());
    return;
  }
  const uint64_t region_base = reinterpret_cast<uint64_t>(info.BaseAddress);
  const uint64_t region_end = region_base + info.RegionSize;
  const char* state = info.State == MEM_COMMIT
                          ? "committed"
                          : (info.State == MEM_RESERVE ? "reserved but not committed" : "free");
  if (info.State == MEM_FREE) {
    MEMORY_BASIC_INFORMATION previous = {};
    uint64_t previous_end = 0;
    if (at >= 0x1000 && VirtualQuery(reinterpret_cast<LPCVOID>(at - 1), &previous, sizeof(previous)) &&
        previous.State != MEM_FREE) {
      previous_end = reinterpret_cast<uint64_t>(previous.BaseAddress) + previous.RegionSize;
    }
    BFBC_LOG_WARN("bfbc fault: memory: {} of host 0x{:X} is in free address space; the region below "
                 "ends at 0x{:X} ({} bytes before it); this free region starts at 0x{:X} size "
                 "0x{:X}",
                 op, at, previous_end, previous_end ? at - previous_end : 0, region_base,
                 info.RegionSize);
    return;
  }
  if (at >= region_end) {
    BFBC_LOG_WARN("bfbc fault: memory: {} of host 0x{:X} is {} bytes past the end of a {} region "
                 "[0x{:X}, 0x{:X}) size 0x{:X} protect 0x{:X} - an access just outside something "
                 "that exists",
                 op, at, at - region_end, state, region_base, region_end, info.RegionSize,
                 info.Protect);
    return;
  }
  BFBC_LOG_WARN("bfbc fault: memory: {} of host 0x{:X} is inside a {} region [0x{:X}, 0x{:X}) size "
               "0x{:X} protect 0x{:X} (0x{:X} bytes into it)",
               op, at, state, region_base, region_end, info.RegionSize, info.Protect,
               at - region_base);
}

// A guest thread stack is mapped as [stack_limit, stack_base) with a no-access guard page at
// stack_base, and the thread starts with r1 pointing at stack_base itself. A PowerPC frame
// reaches *upwards* from its stack pointer, so a title whose outermost thread frame has any
// local at all reaches into that guard page: on the console that memory is part of the thread's
// own frame, here it faults. Opening that one page reproduces the console. The bottom guard page
// is left exactly as it is, because that is the one that catches a real stack overflow.
constexpr uint32_t kGuestStackRangeBegin = 0x70000000;
constexpr uint32_t kGuestStackRangeEnd = 0x7F000000;
constexpr int kStackGuardRepairsAllowed = 64;

bool StackGuardRepairEnabled() {
  static const bool enabled = [] {
    char value[8] = {};
    if (GetEnvironmentVariableA("BFBC_STACK_GUARD_REPAIR", value,
                                static_cast<DWORD>(sizeof(value))) == 0) {
      return true;
    }
    return value[0] != '0';
  }();
  return enabled;
}

// One page can be answered more than once: making the memory valid is the first answer, and if the
// dispatcher re-dispatches the same fault instead of resuming the faulting instruction, answering once
// more without touching anything. Bounded either way, and which case actually happens can be read
// from the log.
enum class GuardPageAnswer { kNotOurs, kRepair, kRetry };

// Set on the thread that is doing this file's own deliberate read of a guard page, so the handler can
// tell a fault it asked for from one the title produced. The deliberate one gets no full report: the
// self-test's own lines already say what happened, and a full report of it costs about three seconds
// of scanning that no run should pay for a known answer.
thread_local bool self_test_read_active = false;

GuardPageAnswer DecideGuardPageAnswer(uint32_t page, rex::kernel::BaseHeap* heap,
                                     uint32_t page_size, uint32_t fault_address,
                                     uint32_t stack_pointer, uint32_t* out_allocation_base,
                                     uint32_t* out_allocation_size) {
  constexpr int kSlotCount = 64;
  static uint32_t pages[kSlotCount] = {};
  static int answers[kSlotCount] = {};
  for (int i = 0; i < kSlotCount; ++i) {
    if (pages[i] == page) {
      if (answers[i] >= 2) return GuardPageAnswer::kNotOurs;
      ++answers[i];
      return GuardPageAnswer::kRetry;
    }
  }

  // A page seen for the first time is only the right one to open if the pages around it say so. A
  // thread's frame reaching *upwards* past the top of its usable stack lands on a page that is
  // no-access with its own readable and writable stack directly *below* it. A stack that overflows
  // *downwards* lands on a page that is no-access with the readable and writable stack directly
  // *above* it: that one is never touched, because letting it through would hide a real overflow.
  // Both cases have a readable writable stack below/above, so the neighbours alone cannot tell them
  // apart - the stack pointer decides (see below).
  uint32_t protect = 0;
  const bool have_protect = heap->QueryProtect(page, &protect);
  if (!have_protect || protect != rex::kernel::kMemoryProtectNoAccess) {
    BFBC_LOG_WARN("bfbc fault: the page at guest 0x{:08X} is not the guard page above a thread stack: "
                 "QueryProtect {} protect=0x{:X}, and no-access is 0x{:X}",
                 page, have_protect ? "reported" : "failed", protect,
                 static_cast<uint32_t>(rex::kernel::kMemoryProtectNoAccess));
    return GuardPageAnswer::kNotOurs;
  }
  uint32_t below_protect = 0;
  if (!heap->QueryProtect(page - page_size, &below_protect) ||
      (below_protect & (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite)) !=
          (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite)) {
    BFBC_LOG_WARN("bfbc fault: the page at guest 0x{:08X} is no-access but the page below it is not a "
                 "readable writable stack (protect=0x{:X}), so this is not the memory above a stack",
                 page, below_protect);
    return GuardPageAnswer::kNotOurs;
  }

  // Which side of the stack this is, decided by the thread's own stack pointer. The first version of
  // this test asked what was mapped on the page *above* the fault and refused when that was readable
  // and writable, which was sound under 0.10: this title's initial stack was followed by free address
  // space, so anything readable above a no-access page meant the stack had grown down into it.
  // 0.11.0-dev.g351bc94d lays the initial stack out differently: the usable part ends at guest
  // 0x70180000, a 64 KB no-access block follows it (the runtime's own answer is [0x170180000,
  // 0x170190000) at protect 0x1), and there is readable writable memory above that block - so the
  // neighbour test called a reach-up from the top of the stack a downward overflow, the deliberate
  // read of the self-test was never repaired, and the title died on an unhandled read of 0x70180000
  // with its stack pointer at 0x7017F030 (logs/bfbc_290.log, 2026-11-14). An access at or above the
  // current stack pointer cannot be a stack growing down, whatever happens to be mapped around it; an
  // access below it is exactly that, and is left alone as before.
  if (stack_pointer >= kGuestStackRangeBegin && stack_pointer < kGuestStackRangeEnd) {
    if (fault_address < stack_pointer) {
      BFBC_LOG_WARN("bfbc fault: the page at guest 0x{:08X} lies below this thread's stack pointer at "
                    "0x{:08X}, which is where a stack overflowing downwards lands; left as it is",
                    page, stack_pointer);
      return GuardPageAnswer::kNotOurs;
    }
  } else {
    // No usable stack pointer to ask, so fall back to the shape of the mapping and say so: this is the
    // only case where "readable above" is treated as an overflow.
    uint32_t above_protect = 0;
    if (heap->QueryProtect(page + page_size, &above_protect) &&
        (above_protect & (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite)) ==
            (rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite)) {
      BFBC_LOG_WARN("bfbc fault: no usable stack pointer for this fault, and the page at guest "
                    "0x{:08X} has a readable writable stack above it, so on the mapping alone this "
                    "looks like a stack overflowing downwards; left as it is", page);
      return GuardPageAnswer::kNotOurs;
    }
  }

  // Only for the log: what the runtime says the extent of this page's allocation is, and whether that
  // answer is usable at all. Measured here on 2026-11-11 for the page above this title's initial
  // stack pointer, guest 0x70190000: the heap answered guest 0x30140000 of 393216 bytes, which is not a
  // range that contains the page. The host's VirtualQuery answers differently again - one committed
  // no-access block [0x170190000, 0x1701B0000), because it merges this guard page with the unused stack
  // heap after it. Neither extent tells a top guard page from a bottom one, which is why the decision
  // above rests on the three protections alone. In 0.10 this was QueryBaseAndSize, which took the page in
  // and out; the 0.11 form names the address in the parameter and fills a region struct
  // (rex/kernel/heap.h:291), and whether its answer is any better is what the log line below says.
  rex::kernel::HeapAllocation region{};
  region.base_address = page;
  const bool answered = heap->QueryRegionInfo(page, &region);
  uint32_t allocation_base = region.allocation_base;
  uint32_t allocation_size = region.allocation_size;
  const bool extent_usable =
      answered && allocation_base <= page && page < allocation_base + allocation_size;
  if (extent_usable) {
    *out_allocation_base = allocation_base;
    *out_allocation_size = allocation_size;
  } else {
    BFBC_LOG_WARN("bfbc fault: the heap's extent answer for guest 0x{:08X} was {} (base 0x{:08X}, {} "
                 "bytes), which does not contain the page, so the three protections above are all this "
                 "decision has to go on",
                 page, answered ? "given" : "refused", allocation_base, allocation_size);
    allocation_base = 0;
    allocation_size = 0;
  }
  for (int i = 0; i < kSlotCount; ++i) {
    if (pages[i] == 0) {
      pages[i] = page;
      answers[i] = 1;
      return GuardPageAnswer::kRepair;
    }
  }
  return GuardPageAnswer::kNotOurs;
}

// Returns true when the faulting instruction can be run again because this code made its memory
// valid. Works in guest addresses through the runtime's own heap, so the runtime's bookkeeping
// stays correct.
bool TryOpenStackGuardPage(const EXCEPTION_RECORD* record) {
  if (!StackGuardRepairEnabled()) return false;

  auto* thread_state = rex::kernel::ThreadState::Get();
  if (!thread_state || !thread_state->GetAddressSpace()) return false;
  rex::kernel::GuestAddressSpace* memory = thread_state->GetAddressSpace();

  const uint64_t host_address = static_cast<uint64_t>(record->ExceptionInformation[1]);
  const uint64_t membase = reinterpret_cast<uint64_t>(memory->GetVirtualMembase());
  if (host_address <= membase || host_address - membase >= 0x100000000ull) return false;
  const uint32_t guest_address = static_cast<uint32_t>(host_address - membase);
  // Do not act on a translation that does not round-trip; the 0x7xxxxxxx heap is mapped flat,
  // and anything that is not should not be touched here.
  if (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(memory->TranslateVirtual(guest_address))) !=
      host_address) {
    return false;
  }
  if (guest_address < kGuestStackRangeBegin || guest_address >= kGuestStackRangeEnd) return false;

  const uint32_t page = guest_address & ~0xFFFu;
  auto* heap = memory->LookupHeap(page);
  if (!heap) return false;
  const uint32_t page_size = heap->GetPageSize();
  if (!page_size) return false;

  // The thread's own stack pointer: the thing that says which side of the stack an access came from
  // (DecideGuardPageAnswer). Zero means it is not available and the decision falls back to the shape
  // of the mapping, as it did before.
  auto* context = thread_state->GetContext();
  const uint32_t stack_pointer = context ? context->r1.u32 : 0u;

  uint32_t allocation_base = 0;
  uint32_t allocation_size = 0;
  const GuardPageAnswer answer =
      DecideGuardPageAnswer(page, heap, page_size, guest_address, stack_pointer, &allocation_base,
                            &allocation_size);
  if (answer == GuardPageAnswer::kNotOurs) return false;
  if (answer == GuardPageAnswer::kRetry) {
    BFBC_LOG_WARN("bfbc fault: the fault at guest 0x{:08X} was dispatched again after the page was "
                 "opened, so the access is being let through once more - if the same fault is reported "
                 "a third time, the guard page was not what stopped this run", page);
    return true;
  }

  static int repairs = 0;
  if (repairs >= kStackGuardRepairsAllowed) {
    BFBC_LOG_WARN("bfbc fault: would open the guard page at guest 0x{:08X} again but the limit of {} "
                 "repairs has been reached",
                 page, kStackGuardRepairsAllowed);
    return false;
  }
  uint32_t old_protect = 0;
  if (!heap->Protect(page, page_size, rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite,
                     &old_protect)) {
    BFBC_LOG_WARN("bfbc fault: could not change the protection of the guard page at guest 0x{:08X}",
                 page);
    return false;
  }
  ++repairs;
  BFBC_LOG_WARN("bfbc fault: repaired: guest 0x{:08X} is a no-access page with a readable writable "
                "stack directly below it and the fault at or above this thread's stack pointer at "
                "0x{:08X}, which is the memory above a thread's initial stack pointer. The title's "
                "outermost thread frame reaches up into it, which is ordinary memory on Xbox 360 "
                "hardware, so this one page is now readable and writable and the access will be "
                "retried ({} repaired so far; the page below a stack, where a real overflow lands, is "
                "left alone). The heap's usable extent for it, if it gave one: guest 0x{:08X} of {} "
                "bytes.",
                page, stack_pointer, repairs, allocation_base, allocation_size);
  return true;
}

void DoStackGuardSelfTest(const char* origin) {
  static bool done = false;
  if (done || !StackGuardRepairEnabled()) return;
  done = true;

  // A fault the title produces once in ten sessions is too expensive to be the only test of the code
  // written for it. This reads the top guard page of the calling guest thread's own stack: the same
  // shape, on a real thread stack, through the same handler. If the repair works, the read completes
  // and the bytes are the stack junk the runtime filled the region with; if it does not, the process
  // stops here, which is a far cheaper way to learn that than at the one moment the title needs it.
  auto* thread_state = rex::kernel::ThreadState::Get();
  if (!thread_state || !thread_state->GetAddressSpace()) return;
  rex::kernel::GuestAddressSpace* memory = thread_state->GetAddressSpace();
  auto* context = thread_state->GetContext();
  if (!context) return;
  const uint32_t sp = context->r1.u32;
  if (sp < kGuestStackRangeBegin || sp >= kGuestStackRangeEnd) return;
  auto* heap = memory->LookupHeap(sp);
  if (!heap) return;
  const uint32_t page_size = heap->GetPageSize();
  if (!page_size) return;

  uint32_t guard = 0;
  for (uint32_t page = (sp & ~(page_size - 1)) + page_size; page < kGuestStackRangeEnd;
       page += page_size) {
    if (memory->LookupHeap(page) != heap) break;  // off this thread's allocation
    uint32_t protect = 0;
    if (!heap->QueryProtect(page, &protect)) break;
    if (protect == rex::kernel::kMemoryProtectNoAccess) {
      guard = page;
      break;
    }
  }
  if (!guard) {
    BFBC_LOG_WARN("bfbc fault: self-test from {}: no no-access page above this guest thread's stack at "
                 "0x{:08X}, so the guard-page repair has nothing to check",
                 origin, sp);
    return;
  }
  BFBC_LOG_WARN("bfbc fault: self-test from {}: reading the top guard page of this guest thread's "
               "stack at guest 0x{:08X} deliberately, to exercise the repair path instead of waiting "
               "for a title that needs it", origin, guard);
  self_test_read_active = true;
  const uint32_t value = *reinterpret_cast<const uint32_t*>(memory->TranslateVirtual(guard));
  self_test_read_active = false;
  BFBC_LOG_WARN("bfbc fault: self-test: the read at guest 0x{:08X} completed and returned 0x{:08X}; the "
               "page was opened and the faulting instruction was run again. The value is not the proof: "
               "0.10 filled a fresh guest thread stack with 0xBEBEBEBE and 0.11 leaves this page zeroed, so "
               "the only thing that says the repair works is that the read returned at all", guard, value);
}

void LogStackFromHere(const char* prefix) {
  void* frames[32] = {};
  // The first frames are this function, the handler and the OS dispatcher; the
  // faulting frames are behind them.
  const USHORT captured = RtlCaptureStackBackTrace(3, 32, frames, nullptr);
  for (USHORT i = 0; i < captured; ++i) {
    char described[256] = {};
    DescribeAddress(frames[i], described, sizeof(described));
    BFBC_LOG_WARN("{} stack #{:02d} {}", prefix, i, described);
  }
}

// The guest side of a fault. The recompiled code keeps its state in a PPCContext that
// the runtime binds per thread, so on a guest thread we can say what the *title* was
// doing: `lr` is where it will return to, `last_indirect_target` is the function it
// just entered through a virtual call, and the r1 back-chain is a full guest stack —
// whose addresses are exactly the names the generated code uses (`sub_82…`), so each
// line is directly greppable under generated/default/.
uint32_t LoadGuestU32(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  uint32_t value = 0;
  std::memcpy(&value, memory->TranslateVirtual(address), sizeof(value));
  return __builtin_bswap32(value);
}

// PowerPC frames in this title are built two ways: the link stored inside the frame
// (`stw r12,8(r1)`) or `mflr r12; stw r12,-8(r1); stwu r1,-N(r1)` — that store happens
// before r1 moves, so the link ends up at [caller_sp - 8], where caller_sp is the value
// saved at [r1+0]. Try both and say which one matched. The title's image range comes
// from the generated bfbc_pch.h (REX_IMAGE_BASE 0x82000000, code ends at 0x82BD43BC).
constexpr uint32_t kImageBase = 0x82000000u;
constexpr uint32_t kImageEnd = 0x83000000u;

bool InTitleImage(uint32_t address) {
  return address >= kImageBase && address < kImageEnd;
}

bool LooksLikeGuestAddress(uint32_t address) {
  return address >= 0x00100000u && address < 0xE0000000u;
}

// A guest address can look entirely plausible and still map outside the mapped arena, in
// which case the read itself faults - inside the reporter. Observed in logs/bfbc_141.log:
// five nested access violations recorded at this file's own code, which destroyed the very
// stack the report exists to capture (the guest was reading 0x705B0000, just past the end
// of its mapped stack). Guard the reads and end the walk with a line that says why.
bool TryLoadGuestU32(rex::kernel::GuestAddressSpace* memory, uint32_t address, uint32_t& out) {
  __try {
    out = LoadGuestU32(memory, address);
    return true;
  } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                              : EXCEPTION_CONTINUE_SEARCH) {
    return false;
  }
}

// `tag` names why the walk was asked for: a stack captured at a decision the title made
// ("disc-error") must not read in the log like one captured at a fault.
void LogGuestStack(::PPCContext* context, rex::kernel::GuestAddressSpace* memory, const char* tag) {
  uint32_t frame = context->r1.u32;
  for (int depth = 0; depth < 24 && LooksLikeGuestAddress(frame); ++depth) {
    uint32_t caller_sp = 0;
    if (!TryLoadGuestU32(memory, frame, caller_sp)) {
      BFBC_LOG_WARN("bfbc {}: guest stack walk stopped at frame=0x{:08X}: reading the caller "
                   "frame pointer faulted, that address is outside the mapped arena",
                   tag, frame);
      return;
    }
    uint32_t link_in_frame = 0, link_below_caller = 0;
    TryLoadGuestU32(memory, frame + 8, link_in_frame);
    if (LooksLikeGuestAddress(caller_sp)) {
      TryLoadGuestU32(memory, caller_sp - 8, link_below_caller);
    }
    if (InTitleImage(link_in_frame)) {
      BFBC_LOG_WARN("bfbc {}: guest stack #{:02d} frame=0x{:08X} return=0x{:08X} (link in frame)",
                   tag, depth, frame, link_in_frame);
    } else if (InTitleImage(link_below_caller)) {
      BFBC_LOG_WARN(
          "bfbc {}: guest stack #{:02d} frame=0x{:08X} return=0x{:08X} (link below caller sp)",
          tag, depth, frame, link_below_caller);
    } else {
      BFBC_LOG_WARN(
          "bfbc {}: guest stack walk stopped at frame=0x{:08X}: caller_sp=0x{:08X}, "
          "link candidates 0x{:08X} / 0x{:08X} are outside the title image",
          tag, frame, caller_sp, link_in_frame, link_below_caller);
      return;
    }
    if (!LooksLikeGuestAddress(caller_sp) || caller_sp <= frame) return;
    frame = caller_sp;
  }
}

// Every error path in this title carries its own message as a pointer into read-only
// data: the report helpers (0x8258F9E8, 0x82591430) and the shutdown chain all take a
// rodata address, and the string the shutdown chain passes is still in r4 when the title
// bugchecks. So print whatever the dying thread can still point at — that is the game
// saying why it is quitting, in its own words.
std::string ReadGuestCString(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  if (!InTitleImage(address)) return {};
  std::string text;
  for (uint32_t i = 0; i < 128; ++i) {
    char ch = 0;
    std::memcpy(&ch, memory->TranslateVirtual(address + i), sizeof(ch));
    if (ch == '\0') break;
    if (ch < 0x20 || ch >= 0x7F) return {};
    text.push_back(ch);
  }
  // One printable word is enough to be worth printing; anything shorter is noise.
  return text.size() >= 4 ? text : std::string();
}

void LogGuestStrings(rex::kernel::GuestAddressSpace* memory, ::PPCContext* context, uint32_t frame) {
  const uint32_t candidates[] = {context->r3.u32,  context->r4.u32,  context->r5.u32,
                                 context->r10.u32, context->r11.u32, context->r12.u32,
                                 static_cast<uint32_t>(context->lr), context->ctr.u32};
  uint32_t printed = 0;
  uint32_t seen[16] = {};
  uint32_t seen_count = 0;
  for (uint32_t index = 0; index < sizeof(candidates) / sizeof(candidates[0]) && printed < 12;
       ++index) {
    const std::string text = ReadGuestCString(memory, candidates[index]);
    if (text.empty()) continue;
    ++printed;
    BFBC_LOG_WARN("bfbc fault: guest string from r{:02d} at 0x{:08X}: {}", index, candidates[index],
                 text);
  }
  // Then whatever the frames themselves hold: the strings a title passes to its own
  // report helpers stay on the stack long after the call that used them.
  for (uint32_t offset = 0; offset < 0x800 && printed < 12; offset += 4) {
    if (!LooksLikeGuestAddress(frame + offset)) break;
    const uint32_t value = LoadGuestU32(memory, frame + offset);
    if (!InTitleImage(value)) continue;
    bool already = false;
    for (uint32_t i = 0; i < seen_count; ++i) {
      if (seen[i] == value) already = true;
    }
    if (already) continue;
    if (seen_count < 16) seen[seen_count++] = value;
    const std::string text = ReadGuestCString(memory, value);
    if (text.empty()) continue;
    ++printed;
    BFBC_LOG_WARN("bfbc fault: guest string at sp+0x{:03X} -> 0x{:08X}: {}", offset, value, text);
  }
  if (printed == 0) BFBC_LOG_WARN("bfbc fault: no strings reachable from the dying thread");
}

// Read the title's own arguments for leaving. The shutdown chain
// (generated/default/bfbc_recomp.76.cpp:26520-26539) reports through sub_82907D50 four
// times with read-only pointers 0x82BE3A48/54/58/5C and then calls KeBugCheck(0); the
// "allocation is too large" guard reports the string at 0x82BDF908
// (generated/default/bfbc_recomp.109.cpp:14792). Those arguments are the game's own
// explanation for quitting, so print what is actually stored there — as bytes, and as text
// in either encoding this title uses — and follow whatever pointers turn up.
// What to print, with why: each of these is a constant the death path names, so the log
// line explains itself instead of being a row of hex someone has to look up again.
struct ExitReportProbe {
  uint32_t address;
  const char* why;
};

const ExitReportProbe kExitReportArguments[] = {
    // The two pointer pairs sub_82907DB0 (the MSL exit) hands to sub_82907D50 while it
    // tears the runtime down.
    {0x82BE3A40u, "exit: argument pair for sub_82907D50 (1/2)"},
    {0x82BE3A50u, "exit: argument pair for sub_82907D50 (2/2)"},
    // The engine's own words on the death path. These addresses come from the generated
    // lis/addi pairs: `lis r11,-32252` is 0x82040000, **not** 0x82160000 - an earlier
    // version of this table probed 0x8215F65C for the first one and printed only zeros.
    {0x8203F41Cu, "sub_8258F9E8 reporter outer format (recomp.4.cpp:15203-15208)"},
    {0x8203F4D0u, "r5 string for sub_82593A80 from sub_825943C0 (recomp.112.cpp:15424-15430)"},
    {0x8203F65Cu, "sub_8258F9E8 argument at the 200-iteration report (recomp.50.cpp:13600-13606)"},
    {0x8203F824u, "r5 string for sub_8258FE78 from sub_825943C0 (recomp.112.cpp:15439-15443)"},
    {0x8203F834u, "sub_825943C0 operand-type message 1, via [r1+80] (recomp.112.cpp:16018)"},
    {0x8203F85Cu, "sub_825943C0 operand-type message 2, via [r1+84] (recomp.112.cpp:16040)"},
    {0x8203F87Cu, "sub_825943C0 operand-type message 3, via [r1+88] (recomp.112.cpp:16064)"},
    // The value, evaluator loads into f29 for its fcmpu: `lfd f29, 8104(r10)` with r10 =
    // 0x82000000 gives 0x82001FA8, so dump the block around it (recomp.112.cpp:14258-14269).
    {0x82001F80u, "double constant sub_825943C0 compares against (f29)"},
    // exit()'s own state, corrected the same way: lis -32026 = 0x82E60000,
    // lis -32025 = 0x82E70000, lis -32066 = 0x82BE0000 (recomp.76.cpp:26422-26461).
    {0x82E5E110u, "exit() guard flags at 0x82E5E114/118/11C"},
    {0x82E769B0u, "exit() _onexit table bounds"},
};

uint16_t LoadGuestU16At(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  uint16_t value = 0;
  std::memcpy(&value, memory->TranslateVirtual(address), sizeof(value));
  return static_cast<uint16_t>(__builtin_bswap16(value));
}

std::string ReadGuestU16CString(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  if (!InTitleImage(address)) return {};
  std::string text;
  for (uint32_t i = 0; i < 128; ++i) {
    const uint16_t unit = LoadGuestU16At(memory, address + i * 2);
    if (unit == 0) break;
    if (unit < 0x20 || unit >= 0x7F) return {};
    text.push_back(static_cast<char>(unit));
  }
  return text.size() >= 4 ? text : std::string();
}

void LogGuestBytes(rex::kernel::GuestAddressSpace* memory, uint32_t address, uint32_t count) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string hex, text;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t byte = static_cast<uint8_t>(*memory->TranslateVirtual(address + i));
    if (i != 0 && (i % 4) == 0) {
      hex.push_back(' ');
      text.push_back(' ');
    }
    hex.push_back(kHex[byte >> 4]);
    hex.push_back(kHex[byte & 0xF]);
    text.push_back((byte >= 0x20 && byte < 0x7F) ? static_cast<char>(byte) : '.');
  }
  BFBC_LOG_WARN("bfbc fault: data at 0x{:08X}: {} | {}", address, hex, text);
}

// Only read addresses whose pages are actually committed. Two things learned the hard way:
// an unguarded read of a stray value off the stack is itself reported as a guest access
// violation, and **LookupHeap only says an address falls inside a heap range** - reserved,
// uncommitted pages fault just the same, so the page state has to be asked about too.
bool GuestBacked(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  auto* heap = memory->LookupHeap(address);
  if (!heap) return false;
  rex::kernel::HeapAllocation info{};
  if (!heap->QueryRegionInfo(address, &info)) return false;
  return (info.state & rex::kernel::kMemoryAllocationCommit) != 0 &&
         (info.protect & rex::kernel::kMemoryProtectRead) != 0;
}

uint32_t LoadGuestByteChecked(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  if (!GuestBacked(memory, address)) return 0xFFFF;
  return static_cast<uint8_t>(*memory->TranslateVirtual(address));
}

uint32_t LoadGuestWordChecked(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  if (!GuestBacked(memory, address + 1)) return 0xFFFF;
  return LoadGuestU16At(memory, address);
}

uint32_t LoadGuestDwordChecked(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  if (!GuestBacked(memory, address + 3)) return 0xFFFFFFFFu;
  return LoadGuestU32(memory, address);
}

// Same as ReadGuestCString but for text the title built in its own heap - script chunk names
// and error messages live there, not in the image.
std::string ReadBackedCString(rex::kernel::GuestAddressSpace* memory, uint32_t address) {
  std::string text;
  for (uint32_t i = 0; i < 128; ++i) {
    if (!GuestBacked(memory, address + i)) break;
    const char ch = *memory->TranslateVirtual(address + i);
    if (ch == '\0') break;
    if (ch < 0x20 || ch >= 0x7F) return {};
    text.push_back(ch);
  }
  return text.size() >= 4 ? text : std::string();
}

// The script engine's error exit (sub_82591430, generated/default/bfbc_recomp.66.cpp:14405-
// 14469) leaves a fingerprint in the state object it was handed: the error code as a byte at
// [state+6], the C-call counter zeroed as a u16 at [state+52], and a flag set at [state+55].
// Nothing prints the error itself - the exit path is `exit(EXIT_FAILURE)` after finding no
// error frame ([state+112] == 0) and no panic handler ([[state+16]+88] == 0) - so scan the
// guest stack for a pointer to such an object and print the fields that say what failed.
// The script engine's error exit (sub_82591430, generated/default/bfbc_recomp.66.cpp:14405-
// 14435) takes the fatal route when it finds no error frame and no panic handler: it stores
// the error code as a byte at [state+6], skips the longjmp because [state+112] == 0, and
// leaves through exit(EXIT_FAILURE) because [[state+16]+88] == 0. [state+48] is the value
// engine's stack size (the same function compares it against 20000), so an object that
// satisfies all four is the state. Nothing else prints the error itself, so find the object
// and print the fields that say what failed.
bool LooksLikeScriptState(rex::kernel::GuestAddressSpace* memory, uint32_t candidate) {
  if (candidate < 0x01000000u) return false;
  for (uint32_t probe = 3; probe <= 0x5F; probe += 0x10) {
    if (!GuestBacked(memory, candidate + probe)) return false;
  }
  const uint32_t error_code = LoadGuestByteChecked(memory, candidate + 6);
  if (error_code == 0u || error_code == 0xFFFFu || error_code > 9u) return false;
  if (LoadGuestDwordChecked(memory, candidate + 112) != 0u) return false;
  const uint32_t globals = LoadGuestDwordChecked(memory, candidate + 16);
  if (LoadGuestDwordChecked(memory, globals + 88) != 0u) return false;
  const uint32_t value_stack_size = LoadGuestDwordChecked(memory, candidate + 48);
  return value_stack_size != 0u && value_stack_size != 0xFFFFFFFFu &&
         value_stack_size <= 0x100000u;
}

void ReportScriptState(rex::kernel::GuestAddressSpace* memory, const char* source_kind, uint32_t where,
                       uint32_t candidate) {
  const uint32_t error_code = LoadGuestByteChecked(memory, candidate + 6);
  const uint32_t globals = LoadGuestDwordChecked(memory, candidate + 16);
  const uint32_t value_stack_size = LoadGuestDwordChecked(memory, candidate + 48);
  BFBC_LOG_WARN(
      "bfbc fault: script state 0x{:08X} (in {} 0x{:08X}) : error code={} globals=0x{:08X} "
      "value stack size={} error frame=0x{:08X} panic handler=0x{:08X}",
      candidate, source_kind, where, error_code, globals, value_stack_size,
      LoadGuestDwordChecked(memory, candidate + 112), LoadGuestDwordChecked(memory, globals + 88));
  LogGuestBytes(memory, candidate, 0x60);
  // Two hops: the state points at its value stack, and the error message is a string object
  // on that stack. Following pointers and printing anything printable is how the message
  // reaches the log - the title itself never prints it.
  for (uint32_t field = 0; field < 0x60; field += 4) {
    const uint32_t hop_one = LoadGuestDwordChecked(memory, candidate + field);
    if (!GuestBacked(memory, hop_one + 0x3F)) continue;
    std::string text = ReadBackedCString(memory, hop_one);
    if (!text.empty()) {
      BFBC_LOG_WARN("bfbc fault:   state +0x{:02X} -> 0x{:08X}: {}", field, hop_one, text);
      continue;
    }
    for (uint32_t inner = 0; inner < 0x40; inner += 4) {
      const uint32_t hop_two = LoadGuestDwordChecked(memory, hop_one + inner);
      if (!GuestBacked(memory, hop_two)) continue;
      text = ReadBackedCString(memory, hop_two);
      if (text.empty()) continue;
      BFBC_LOG_WARN("bfbc fault:   state +0x{:02X} -> 0x{:08X} +0x{:02X} -> 0x{:08X}: {}", field,
                   hop_one, inner, hop_two, text);
    }
  }
}

void LogScriptState(rex::kernel::GuestAddressSpace* memory, uint32_t sp) {
  if (sp < 0x400u) return;
  uint32_t found = 0;
  // First the dying thread's stack: whoever called the error exit still holds the state in a
  // saved register or local.
  for (uint32_t offset = 0; offset < 0xA00 && found < 4; offset += 4) {
    const uint32_t address = sp + offset - 0x200;
    const uint32_t candidate = LoadGuestDwordChecked(memory, address);
    if (!LooksLikeScriptState(memory, candidate)) continue;
    ReportScriptState(memory, "stack", address, candidate);
    ++found;
  }
  // Then the title's own globals: an engine keeps its main script state in a global pointer.
  // Pages are asked about a page at a time, not a dword at a time, because this runs while
  // the process is already dying.
  for (uint32_t block = 0x82BE0000u; block < 0x82F00000u && found < 6; block += 0x10000) {
    bool block_readable = true;
    for (uint32_t page = 0; page < 0x10000; page += 0x1000) {
      if (!GuestBacked(memory, block + page)) {
        block_readable = false;
        break;
      }
    }
    if (!block_readable) continue;
    for (uint32_t address = block; address < block + 0x10000 && found < 6; address += 4) {
      const uint32_t candidate = LoadGuestU32(memory, address);
      if (!LooksLikeScriptState(memory, candidate)) continue;
      ReportScriptState(memory, "global", address, candidate);
      ++found;
    }
  }
  if (found == 0) {
    BFBC_LOG_WARN("bfbc fault: no object matched the error-exit fingerprint on the stack or in "
                 "the title's globals");
  }
}

void LogGuestData(rex::kernel::GuestAddressSpace* memory, uint32_t sp) {
  for (const ExitReportProbe& probe : kExitReportArguments) {
    if (!InTitleImage(probe.address)) continue;
    BFBC_LOG_WARN("bfbc fault: probe {} at 0x{:08X}", probe.why, probe.address);
    LogGuestBytes(memory, probe.address, 48);
    for (uint32_t offset = 0; offset < 48; offset += 4) {
      const uint32_t value = LoadGuestU32(memory, probe.address + offset);
      if (!InTitleImage(value)) continue;
      std::string text = ReadGuestCString(memory, value);
      if (text.empty()) text = ReadGuestU16CString(memory, value);
      if (text.empty()) continue;
      BFBC_LOG_WARN("bfbc fault:   data 0x{:08X} -> 0x{:08X}: {}", probe.address + offset, value,
                   text);
    }
  }
  // The function that reaches KeBugCheck(0) fills a 128-byte buffer through
  // `sub_82907ED0(r31+128, r8)` and then tests `[r31+164] == 0` before bug-checking
  // (generated/default/bfbc_recomp.76.cpp:26520-26537). Its prologue is
  // `addi r1,r31,128`, so r1 = sp+128 and the tested word `lwz r11,164(r1)` is at
  // sp+292 — beyond an 0x80 dump, hence 0x100-byte chunks here. PPC caller frames are at
  // **higher** addresses, and the guest walk reaches ~0x330 above sp, so four chunks cover
  // every frame on the path. The frames of the Lua VM (`luaD_throw` and its callers) hold
  // its state pointer in saved r29-r31, which is what the next probe round needs.
  if (sp != 0) {
    for (uint32_t offset = 0; offset < 0x400; offset += 0x100) {
      LogGuestBytes(memory, sp + offset, 0x100);
    }
  }
  LogScriptState(memory, sp);
}

void LogGuestState() {
  auto* thread_state = rex::kernel::ThreadState::Get();
  if (!thread_state || !thread_state->GetContext() || !thread_state->GetAddressSpace()) {
    BFBC_LOG_WARN("bfbc fault: no guest context bound on this thread (host thread)");
    return;
  }
  ::PPCContext* context = thread_state->GetContext();
  rex::kernel::GuestAddressSpace* memory = thread_state->GetAddressSpace();
  BFBC_LOG_WARN(
      "bfbc fault: guest state lr=0x{:08X} last_indirect_target=0x{:08X} sp=0x{:08X} "
      "r3=0x{:08X} r4=0x{:08X} r5=0x{:08X} r6=0x{:08X} r7=0x{:08X} r8=0x{:08X} r9=0x{:08X} "
      "r10=0x{:08X} r12=0x{:08X} ctr=0x{:08X} r31=0x{:08X}",
      static_cast<uint32_t>(context->lr), context->last_indirect_target, context->r1.u32,
      context->r3.u32, context->r4.u32, context->r5.u32, context->r6.u32, context->r7.u32,
      context->r8.u32, context->r9.u32, context->r10.u32, context->r12.u32, context->ctr.u32,
      context->r31.u32);
  LogGuestStack(context, memory, "fault");
  LogGuestStrings(memory, context, context->r1.u32);
  LogGuestData(memory, context->r1.u32);
}

LONG CALLBACK ReportFirstChanceException(PEXCEPTION_POINTERS pointers) {
  const EXCEPTION_RECORD* record = pointers->ExceptionRecord;
  const uint32_t code = static_cast<uint32_t>(record->ExceptionCode);
  if (!IsInteresting(code)) return EXCEPTION_CONTINUE_SEARCH;
  const bool repairable = code == 0xC0000005 || code == 0xC0000006;
  if (repairable && self_test_read_active) {
    // The fault this file asked for on purpose: repair it without a report and without a place in the
    // fault table, because the self-test's own lines already say what happened. If the repair
    // declines, fall through - that failure is exactly what the report is for.
    if (TryOpenStackGuardPage(record)) return EXCEPTION_CONTINUE_EXECUTION;
  }

  char where[256] = {};
  DescribeAddress(record->ExceptionAddress, where, sizeof(where));
  const uint64_t key = code ^ (reinterpret_cast<uintptr_t>(record->ExceptionAddress) << 8);
  FaultReport action = FaultReport::kFull;
  const int occurrence = ShouldReport(key, &action);
  if (action == FaultReport::kSilent) return EXCEPTION_CONTINUE_SEARCH;
  if (action == FaultReport::kCount) {
    BFBC_LOG_WARN("bfbc fault: the same fault again at {} (occurrence {}; full reports stopped at 5)",
                 where, occurrence);
    return EXCEPTION_CONTINUE_SEARCH;
  }

  BFBC_LOG_WARN("bfbc fault: exception 0x{:08X} at {} (info0=0x{:X} info1=0x{:X})", code, where,
               static_cast<uintptr_t>(record->ExceptionInformation[0]),
               static_cast<uintptr_t>(record->ExceptionInformation[1]));
  if (repairable) LogFaultAddressGeometry(record);
  LogStackFromHere("bfbc fault:");
  LogGuestState();
  if (repairable && TryOpenStackGuardPage(record)) {
    return EXCEPTION_CONTINUE_EXECUTION;  // the memory is valid now: run the instruction again
  }
  return EXCEPTION_CONTINUE_SEARCH;  // observation: let normal handling proceed
}

void ReportTerminate() {
  BFBC_LOG_WARN("bfbc fault: std::terminate reached");
  LogStackFromHere("bfbc terminate:");
  if (auto current = std::current_exception()) {
    try {
      std::rethrow_exception(current);
    } catch (const rex::SEHException& exception) {
      // 0.11 spells this type rex::SEHException and its accessors are GetAddress/GetCode
      // (rex/ppc/seh.h:112-154). It is only thrown on POSIX, where a hardware exception inside an
      // SEH scope becomes a C++ exception; on Windows the same faults reach the
      // ExceptionHandler::Handler installed above and never get here. The clause stays so a
      // terminate report says what the fault was rather than "non-std exception".
      char where[256] = {};
      DescribeAddress(reinterpret_cast<const void*>(exception.GetAddress()), where, sizeof(where));
      BFBC_LOG_WARN("bfbc fault: uncaught {} at {} code=0x{:08X}", exception.what(), where,
                    static_cast<uint32_t>(exception.GetCode()));
    } catch (const std::exception& exception) {
      BFBC_LOG_WARN("bfbc fault: uncaught std::exception: {}", exception.what());
    } catch (...) {
      BFBC_LOG_WARN("bfbc fault: uncaught non-std exception");
    }
  }
  rex::log::Flush();
  // Keep the process leaving with a distinct code so the log entry is the thing that
  // gets read, not a crash dialog.
  std::_Exit(0xC0000409);
}

}  // namespace

namespace bfbc {

void InstallFaultReporting() {
  static PVOID handler_registration =
      AddVectoredExceptionHandler(0, &ReportFirstChanceException);  // last handler
  static std::terminate_handler previous_terminate = std::set_terminate(&ReportTerminate);
  (void)previous_terminate;
  BFBC_LOG_WARN("bfbc fault: first-chance reporting installed (handler={})",
               handler_registration ? "ok" : "failed");
}

// Ask for the guest call chain from outside the fault path, on whatever guest thread is
// running. This exists so a decision the title takes - reaching an import that ends the
// session with a dialog - can name the game code that took it: the import's own log line
// shows only the wrapper that calls it, which is never the interesting part.
void LogGuestCallChain(const char* reason) {
  auto* thread_state = rex::kernel::ThreadState::Get();
  if (!thread_state || !thread_state->GetContext() || !thread_state->GetAddressSpace()) {
    BFBC_LOG_WARN("bfbc {}: no guest context bound on this thread, no call chain to read", reason);
    return;
  }
  LogGuestStack(thread_state->GetContext(), thread_state->GetAddressSpace(), reason);
}

// The public entry point for the guard-page check described above; the work itself is in the file's
// own namespace because it uses the same helpers as the fault handler.
void RunStackGuardSelfTest(const char* origin) { DoStackGuardSelfTest(origin); }

}  // namespace bfbc
