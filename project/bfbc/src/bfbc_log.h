// bfbc - the project's own log category.
//
// Up to SDK 0.10 the compat-layer and fault-reporting code logged through REXKRNL_WARN, one of
// the runtime's per-subsystem macros. SDK 0.11 split the categories and moved the macros to the
// registry (docs/site/pages/app/logging.md): the prefixes for kernel, xam, title, codegen and
// rexglue now live in private headers under src, so a project has no kernel macro to borrow.
// Declaring our own category is the supported way, and it is better than what it replaces - the
// runtime gives every category a setting of its own, so the diagnostics of this file can be
// turned up, or off, without raising log.level for the whole game:
//
//     bfbc --log.categories.bfbc=debug
//
// REXLOG_CATEGORY defines rex::log::bfbc; REXLOG_TABLE collects it for Logger::AddCategories,
// which BfbcApp::OnConfigure calls before anything here can log. The wrapper macro keeps the
// call sites in the compat layer short: the text of a message never names its category, because
// log.pattern puts the category in every line.
#pragma once

#include <rex/logging/log_category.h>

REXLOG_CATEGORY(bfbc, "Battlefield Bad Company title-side shims, file tracing and fault reports")

REXLOG_TABLE(kBfbcLogCategories, bfbc)

#define BFBC_LOG_WARN(...) REXLOG_CAT_WARN(rex::log::bfbc, __VA_ARGS__)
#define BFBC_LOG_INFO(...) REXLOG_CAT_INFO(rex::log::bfbc, __VA_ARGS__)
#define BFBC_LOG_DEBUG(...) REXLOG_CAT_DEBUG(rex::log::bfbc, __VA_ARGS__)
// The repeat-suppressed form takes a rex::log::OncePerKey and a key rather than being its own
// level macro: REXLOG_CAT_ONCE(rex::log::bfbc, rex::log::Level::kWarn, once, key, "...").
// The compat layer keeps its own counters (a limit with a running total in the text), which
// carry the counts into the message, so no wrapper is defined here.
