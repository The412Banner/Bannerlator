#pragma once

#include <cstddef>

namespace machlator::darwin {

// Thread-specific data as macOS keeps it. On Apple's arm64 systems TPIDRRO_EL0 holds the address of the running
// thread's table of thread-specific values, and a pthread_key_t is an index into that table: the value of key k is
// table[k]. Programs read and write the table directly instead of calling pthread_getspecific / pthread_setspecific.
// Unity's player does (UnityPlayer.dylib 2020.3.12f1 +0x7af06c / +0x7af07c: "mrs x8, TPIDRRO_EL0; and x8, x8, ~7;
// str x1, [x8, x0, lsl #3]", 87 such reads): with Bionic's keys (0x8000001d) and no table the first write went to
// address 0x4000000e8 (Disco Elysium, 0.1.87 log, right after LC_MAIN).
//
// The table of this runtime: kTsdSlots pointers per thread, slot 0 the table's own address (a value unique to the
// thread, as on macOS). Its address is kept in Bionic's TLS_SLOT_APP, where the patched TPIDRRO_EL0 reads of the game
// (cpu_compat.cpp) find it. The game's pthread keys are indexes of this table in macOS's range (256 and up), and
// pthread_getspecific / pthread_setspecific read and write the same slots, so both ways of access agree.
constexpr size_t kTsdSlots = 1024;

// The calling thread's table, made on first use.
void** tsd_table();
// True when Bionic's TLS_SLOT_APP of the calling thread is empty or holds this runtime's table (and so may be used).
bool tsd_slot_usable();

// pthread_key_create / delete / getspecific / setspecific of the game. Error results are Darwin errno values.
int tsd_key_create(unsigned long* key, void (*destructor)(void*));
int tsd_key_delete(unsigned long key);
void* tsd_get(unsigned long key);
int tsd_set(unsigned long key, const void* value);

}  // namespace machlator::darwin
