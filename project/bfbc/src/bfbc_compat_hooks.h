// Compatibility shims for this title, installed by patching this executable's own
// import table. This is the sanctioned place for game-specific fixes: generated/ is
// never hand-edited, and the runtime itself is a binary SDK we cannot patch.
//
// Why patching the IAT is the only lever: the recompiled guest code lives in this
// executable and calls host (kernel/XAM) entry points as ordinary DLL imports, e.g.
// `__imp__IoDismountVolumeByFileHandle` from rexruntime.dll. A host-side stub
// therefore cannot be overridden by linking our own definition (rexruntime.lib
// resolves it) nor by Memory::SetFunction (that only feeds indirect dispatch, while
// codegen emitted a direct call). Rewriting the IAT slot redirects every call site.
//
// Each entry below records what the runtime does instead and why the shim is the
// right answer for this title. Evidence for the trigger is REPORT.md E11-E12.

#pragma once

namespace bfbc {

/// Replaces host entries in this executable's import table. Call exactly once,
/// before the first guest instruction runs. Returns the number of entries patched.
int InstallCompatHooks();

}  // namespace bfbc
