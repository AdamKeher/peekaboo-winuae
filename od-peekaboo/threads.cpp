/*
 * threads.cpp - peekaboo_thread_values() (peekaboo_threads.h): the core's per-thread values
 * without the compiler's thread-locals, so that closing the library unloads it (2.0.9).
 */
#include "peekaboo_threads.h"

#ifdef _WIN32

PeekabooThreadValues* peekaboo_thread_values(void)
{
    // FreeLibrary unloads a DLL with thread-locals, and this one is trivially destructible.
    static thread_local PeekabooThreadValues values{};
    return &values;
}

#else

#include <pthread.h>

#include <cstdlib>

namespace {

pthread_key_t g_key;
bool g_key_made = false;
pthread_once_t g_once = PTHREAD_ONCE_INIT;
// No key, or no memory for a thread's block: one block for every such thread.
PeekabooThreadValues g_shared{};

void make_key()
{
    // libc's free() releases a thread's block as the thread ends: no function of this library
    // is called then, so a thread may outlive the library.
    g_key_made = pthread_key_create(&g_key, free) == 0;
}

// As the library is unloaded (or the process ends) the key goes with it, and the unloading
// thread's block (the host's, which called the core). Another thread still running keeps its
// block, a few bytes never freed, and libc calls nothing for it.
struct KeyAtUnload
{
    ~KeyAtUnload()
    {
        if (g_key_made) {
            g_key_made = false;
            free(pthread_getspecific(g_key));
            pthread_setspecific(g_key, nullptr);
            pthread_key_delete(g_key);
        }
    }
} g_key_at_unload;

} // namespace

PeekabooThreadValues* peekaboo_thread_values(void)
{
    pthread_once(&g_once, make_key);
    if (!g_key_made) {
        return &g_shared;
    }
    void* values = pthread_getspecific(g_key);
    if (!values) {
        values = calloc(1, sizeof(PeekabooThreadValues));
        if (!values || pthread_setspecific(g_key, values) != 0) {
            free(values);
            return &g_shared;
        }
    }
    return static_cast<PeekabooThreadValues*>(values);
}

#endif
