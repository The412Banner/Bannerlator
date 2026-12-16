#pragma once

// The game's pthread_t (darwin_threads.cpp, "The game's pthread_t"): a handle laid out like the start of Darwin's
// struct _opaque_pthread_t (__sig, __cleanup_stack), holding the host's pthread_t. Bionic's own pthread_t never
// reaches the game: Darwin's pthread_cleanup_push writes into it.

#include <pthread.h>

namespace machlator::darwin {

pthread_t guest_pthread_self();
// The host's pthread_t of a game handle; a host value passes through; 0 for a thread that is gone (joined, or detached
// and ended).
pthread_t guest_to_host(pthread_t t);
// The game handle of a host thread (made for it if it has none yet).
pthread_t guest_of_host(pthread_t host);

}  // namespace machlator::darwin

extern "C" {
pthread_t darwin_pthread_self();
int darwin_pthread_equal(pthread_t a, pthread_t b);
[[noreturn]] void darwin_pthread_exit(void* value);
int darwin_pthread_join_handle(pthread_t th, void** ret);
int darwin_pthread_detach_handle(pthread_t th);
}
