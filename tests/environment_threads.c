#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include "../../core/runtime_abi.h"

size_t encore_os_argc(void);
encore_str encore_os_argv(size_t index);
size_t encore_thread_spawn(void (*entry)(void *), void *payload, void (*cleanup)(void *));
void *encore_thread_join(size_t token);
void encore_thread_release(size_t token);

static atomic_bool start = false;
typedef struct { unsigned index; } worker;

static void exercise(void *payload) {
    (void)payload;
    while (!atomic_load_explicit(&start, memory_order_acquire)) {}
    for (unsigned iteration = 0; iteration < 500; ++iteration) {
        assert(encore_os_argc() > 0);
        encore_str name = encore_os_argv(0);
        assert(encore_str_data(name) != NULL && encore_str_data(name)[0] != '\0');
        encore_str_drop(name);

    }
}

int main(void) {
    worker workers[16];
    size_t tasks[16];
    for (unsigned index = 0; index < 16; ++index) {
        workers[index].index = index;
        tasks[index] = encore_thread_spawn(exercise, &workers[index], NULL);
        assert(tasks[index] != 0);
    }
    atomic_store_explicit(&start, true, memory_order_release);
    for (unsigned index = 0; index < 16; ++index) {
        (void)encore_thread_join(tasks[index]);
        encore_thread_release(tasks[index]);
    }
    return 0;
}
