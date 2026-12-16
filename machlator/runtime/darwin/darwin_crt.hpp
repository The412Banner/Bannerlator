#pragma once

#include <cstdint>
#include <string>

#include "../loader/dyld_compat.hpp"
#include "../loader/symbol_resolver.hpp"

namespace machlator::darwin {

// Registers all Darwin libSystem.B.dylib & libc++.1.dylib compatibility symbols
// into the Mach-O SymbolResolver.
void register_darwin_symbols(
    loader::SymbolResolver& resolver,
    loader::DyldRuntime* dyld,
    const std::string& executable_path);

// Darwin's <ctype.h> classification bits (_CTYPE_A, _CTYPE_D, ...) of the characters 0..255: __DefaultRuneLocale's
// table, which libc++'s ctype<char> uses too.
const uint32_t* darwin_rune_types();

// The game's exit(): what it registered with atexit / __cxa_atexit is kept here, apart from the host C library's list,
// because the process also holds this runtime, the app and the Vulkan driver, whose threads go on running. The host's
// exit() would destroy their static objects under them (Valheim, log 20261210_212527: exit(0) ended in "FORTIFY:
// pthread_mutex_lock called on a destroyed mutex" and SIGABRT on ten threads). guest_exit runs the game's handlers, last
// registered first, flushes stdio, calls the hook and ends the process with _exit.
int guest_cxa_atexit(void (*func)(void*), void* arg, void* dso_handle);
[[noreturn]] void guest_exit(int code);
// exec: the old program's handlers do not run and are gone, as on macOS.
void forget_guest_exit_handlers();
// Called right before the process ends (the runner puts the GPU's power settings back there).
void set_process_end_hook(void (*hook)());
// Runs that hook, once: from guest_exit, and when the game sends SIGKILL to itself (Unity's Mac player does on quit, so
// neither exit() nor its handlers run).
void run_process_end_hook();

}  // namespace machlator::darwin
