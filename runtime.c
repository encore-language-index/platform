#if defined(__linux__) && !defined(__ANDROID__)
#define _GNU_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#define SECURITY_WIN32
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#ifdef __APPLE__
#include <crt_externs.h>
#include <mach-o/dyld.h>
#include <sys/sysctl.h>
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#ifdef _MSC_VER
#pragma comment(linker, "/STACK:8388608")
#endif
#else
#include <pthread.h>
#include <spawn.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <dirent.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#if defined(__linux__) && !defined(__ANDROID__)
extern char **environ;
#elif !defined(__APPLE__)
extern char **environ;
#endif
#endif
/* The include path is supplied by Encore. The relative fallback also
 * supports the .14 bootstrap and SDK sibling-directory development. */
#if defined(__has_include)
# if __has_include(<runtime_abi.h>)
#  include <runtime_abi.h>
# elif __has_include("runtime_abi.h")
#  include "runtime_abi.h"
# else
#  include "../core/runtime_abi.h"
# endif
#else
# include "../core/runtime_abi.h"
#endif
#include "utf8_paths.h"
#include "checked_io.h"
#include "plugin_sdk.h"
#include "owned_waker.h"
#include "sync_runtime.h"
#include "sync_time.h"
#include "sync_channel.h"
#include "sync_mutex.h"
#include "sync_watch.h"
#include "sync_signal.h"
#include "sync_group.h"

typedef void (*encore_thread_entry)(void *);
typedef void (*encore_thread_cleanup)(void *);

bool encore_terminal_is_tty(int32_t fd) {
#ifdef _WIN32
    return fd >= 0 && _isatty(fd) != 0;
#else
    return fd >= 0 && isatty(fd) != 0;
#endif
}

bool encore_terminal_color_enabled(int32_t fd) {
    const char *no_color = getenv("NO_COLOR");
    const char *term = getenv("TERM");
    return encore_terminal_is_tty(fd) && (no_color == NULL || no_color[0] == '\0')
        && (term == NULL || strcmp(term, "dumb") != 0);
}

typedef struct {
#ifdef _WIN32
    HANDLE thread;
#else
    pthread_t thread;
#endif
    encore_thread_entry entry;
    encore_thread_cleanup cleanup;
    void *payload;
    bool started;
    bool joined;
    atomic_bool completed;
    atomic_size_t references;
#ifdef _WIN32
    CRITICAL_SECTION join_lock;
#else
    pthread_mutex_t join_lock;
#endif
} encore_thread_task;

#ifdef _WIN32
static DWORD WINAPI encore_thread_main(LPVOID raw) {
#else
static void *encore_thread_main(void *raw) {
#endif
    encore_thread_task *task = (encore_thread_task *)raw;
    task->entry(task->payload);
    atomic_store_explicit(&task->completed, true, memory_order_release);
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

size_t encore_thread_spawn(encore_thread_entry entry, void *payload, encore_thread_cleanup cleanup) {
    if (entry == NULL) return 0;
    encore_thread_task *task = malloc(sizeof(*task));
    if (task == NULL) return 0;
    task->entry = entry;
    task->cleanup = cleanup;
    task->payload = payload;
    task->started = false;
    task->joined = false;
    atomic_init(&task->completed, false);
    atomic_init(&task->references, 1);
#ifdef _WIN32
    InitializeCriticalSection(&task->join_lock);
#else
    pthread_mutex_init(&task->join_lock, NULL);
#endif
#ifdef _WIN32
    task->thread = CreateThread(NULL, 0, encore_thread_main, task, 0, NULL);
    if (task->thread != NULL) task->started = true;
#else
    if (pthread_create(&task->thread, NULL, encore_thread_main, task) == 0) task->started = true;
#endif
    if (!task->started) {
        task->entry(task->payload);
        atomic_store_explicit(&task->completed, true, memory_order_release);
        task->joined = true;
    }
    return (size_t)(uintptr_t)task;
}

bool encore_thread_is_finished(size_t token) {
    encore_thread_task *task = (encore_thread_task *)(uintptr_t)token;
    return task == NULL || atomic_load_explicit(&task->completed, memory_order_acquire);
}

void *encore_thread_join(size_t token) {
    encore_thread_task *task = (encore_thread_task *)(uintptr_t)token;
    if (task == NULL) return NULL;
#ifdef _WIN32
    EnterCriticalSection(&task->join_lock);
    if (!task->joined && task->started) {
        WaitForSingleObject(task->thread, INFINITE); CloseHandle(task->thread); task->joined = true;
    }
    LeaveCriticalSection(&task->join_lock);
#else
    pthread_mutex_lock(&task->join_lock);
    if (!task->joined && task->started) { pthread_join(task->thread, NULL); task->joined = true; }
    pthread_mutex_unlock(&task->join_lock);
#endif
    return task->payload;
}

void encore_thread_retain(size_t token) {
    encore_thread_task *task = (encore_thread_task *)(uintptr_t)token;
    if (task != NULL) atomic_fetch_add_explicit(&task->references, 1, memory_order_relaxed);
}

void encore_thread_release(size_t token) {
    encore_thread_task *task = (encore_thread_task *)(uintptr_t)token;
    if (task == NULL || atomic_fetch_sub_explicit(&task->references, 1, memory_order_acq_rel) != 1) return;
    encore_thread_join(token);
    if (task->cleanup != NULL) task->cleanup(task->payload);
#ifdef _WIN32
    DeleteCriticalSection(&task->join_lock);
#else
    pthread_mutex_destroy(&task->join_lock);
#endif
    free(task);
}

size_t encore_thread_available_parallelism(void) {
#ifdef _WIN32
    DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count == 0 ? 1 : (size_t)count;
#elif defined(__APPLE__)
    int count = 0;
    size_t size = sizeof(count);
    if (sysctlbyname("hw.logicalcpu", &count, &size, NULL, 0) != 0 || count < 1) return 1;
    return (size_t)count;
#else
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count < 1 ? 1 : (size_t)count;
#endif
}


void *__ehir_pcast(size_t value) {
    return (void *)(uintptr_t)value;
}
encore_str encore_os_core_dir(void) {
    const char *configured = getenv("ENCORE_CORE_DIR");
    if (configured != NULL && configured[0] != '\0') {
        return encore_from_cstr_copy(configured);
    }

    const char *home = getenv("ENCORE_HOME");
    if (home != NULL && home[0] != '\0') {
        size_t len = strlen(home);
        const char *suffix = "/lib/encore/index/core";
        char *path = malloc(len + strlen(suffix) + 1);
        if (path != NULL) {
            memcpy(path, home, len);
            memcpy(path + len, suffix, strlen(suffix) + 1);
            return encore_from_owned_buffer(path, len + strlen(suffix));
        }
    }

    char executable[PATH_MAX];
    size_t executable_len = 0;
#ifdef _WIN32
    DWORD written = GetModuleFileNameA(NULL, executable, (DWORD)sizeof(executable));
    if (written > 0 && written < sizeof(executable)) executable_len = (size_t)written;
#elif defined(__APPLE__)
    uint32_t capacity = (uint32_t)sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity) == 0) executable_len = strlen(executable);
#else
    ssize_t written = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (written > 0) { executable[written] = '\0'; executable_len = (size_t)written; }
#endif
    if (executable_len > 0) {
        char *separator = strrchr(executable, '/');
#ifdef _WIN32
        char *backslash = strrchr(executable, '\\');
        if (backslash != NULL && (separator == NULL || backslash > separator)) separator = backslash;
#endif
        if (separator != NULL) {
            size_t bin_dir_len = (size_t)(separator - executable);
            const char *suffix = "/../lib/encore/index/core";
            char *candidate = malloc(bin_dir_len + strlen(suffix) + 1);
            if (candidate != NULL) {
                memcpy(candidate, executable, bin_dir_len);
                memcpy(candidate + bin_dir_len, suffix, strlen(suffix) + 1);
                char manifest[PATH_MAX];
                int length = snprintf(manifest, sizeof(manifest), "%s/encore.toml", candidate);
                struct stat info;
                if (length > 0 && (size_t)length < sizeof(manifest) && stat(manifest, &info) == 0) {
                    return encore_from_owned_buffer(candidate, bin_dir_len + strlen(suffix));
                }
                free(candidate);
            }
        }
    }

    const char *source = __FILE__;
    const char *separator = strrchr(source, '/');
#ifdef _WIN32
    const char *backslash = strrchr(source, '\\');
    if (backslash != NULL && (separator == NULL || backslash > separator)) separator = backslash;
#endif
    if (separator == NULL) return encore_from_cstr_copy(".");
    size_t len = (size_t)(separator - source);
    char *buffer = malloc(len + 1);
    if (buffer == NULL) return encore_empty_str();
    memcpy(buffer, source, len);
    buffer[len] = '\0';
    return encore_from_owned_buffer(buffer, len);
}
uint64_t encore_clock_ms(uint8_t kind) {
#ifdef _WIN32
    if (kind == 0) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER value;
        value.LowPart = ft.dwLowDateTime;
        value.HighPart = ft.dwHighDateTime;
        return (uint64_t)(value.QuadPart / 10000ULL);
    }

    LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    if (QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&counter) && frequency.QuadPart > 0) {
        return (uint64_t)((counter.QuadPart * 1000ULL) / frequency.QuadPart);
    }
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clockid_t clock_kind = kind == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    if (clock_gettime(clock_kind, &ts) == 0) {
        return ((uint64_t)ts.tv_sec * 1000ULL) + ((uint64_t)ts.tv_nsec / 1000000ULL);
    }

    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0) {
        return ((uint64_t)tv.tv_sec * 1000ULL) + ((uint64_t)tv.tv_usec / 1000ULL);
    }
    return 0ULL;
#endif
}

uint64_t encore_clock_ns(uint8_t kind) {
#ifdef _WIN32
    if (kind == 0) {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        ULARGE_INTEGER value;
        value.LowPart = ft.dwLowDateTime;
        value.HighPart = ft.dwHighDateTime;
        return (uint64_t)(value.QuadPart * 100ULL);
    }

    LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    if (QueryPerformanceFrequency(&frequency) && QueryPerformanceCounter(&counter) && frequency.QuadPart > 0) {
        const uint64_t whole = (uint64_t)(counter.QuadPart / frequency.QuadPart);
        const uint64_t remainder = (uint64_t)(counter.QuadPart % frequency.QuadPart);
        return whole * 1000000000ULL +
               (remainder * 1000000000ULL) / (uint64_t)frequency.QuadPart;
    }
    return (uint64_t)GetTickCount64() * 1000000ULL;
#else
    struct timespec ts;
    clockid_t clock_kind = kind == 0 ? CLOCK_REALTIME : CLOCK_MONOTONIC;
    if (clock_gettime(clock_kind, &ts) == 0) {
        return ((uint64_t)ts.tv_sec * 1000000000ULL) + (uint64_t)ts.tv_nsec;
    }

    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0) {
        return ((uint64_t)tv.tv_sec * 1000000000ULL) + ((uint64_t)tv.tv_usec * 1000ULL);
    }
    return 0;
#endif
}

bool encore_sleep_ms(uint64_t ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
    return true;
#else
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000ULL);
    req.tv_nsec = (long)((ms % 1000ULL) * 1000000ULL);

    while (nanosleep(&req, &req) != 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return true;
#endif
}

encore_str encore_io_read(int32_t fd, size_t max_bytes) {
    if (fd < 0 || max_bytes == 0 || max_bytes > SIZE_MAX - 1) {
        return encore_empty_str();
    }

    char *buffer = malloc(max_bytes + 1);
    if (buffer == NULL) {
        return encore_empty_str();
    }

#ifdef _WIN32
    size_t request = max_bytes > UINT_MAX ? UINT_MAX : max_bytes;
    int bytes_read = _read(fd, buffer, (unsigned int)request);
    if (bytes_read <= 0) {
        free(buffer);
        return encore_empty_str();
    }
    return encore_from_owned_buffer(buffer, (size_t)bytes_read);
#else
    ssize_t bytes_read = read(fd, buffer, max_bytes);
    if (bytes_read <= 0) {
        free(buffer);
        return encore_empty_str();
    }
    return encore_from_owned_buffer(buffer, (size_t)bytes_read);
#endif
}

bool encore_io_wait_readable(int32_t fd, size_t timeout_ms) {
    if (fd < 0) return false;
#ifdef _WIN32
    intptr_t raw_handle = _get_osfhandle(fd);
    if (raw_handle == -1) return false;
    HANDLE handle = (HANDLE)raw_handle;
    DWORD type = GetFileType(handle);
    DWORD timeout = timeout_ms > (size_t)MAXDWORD ? MAXDWORD : (DWORD)timeout_ms;
    if (type == FILE_TYPE_CHAR) {
        DWORD result = WaitForSingleObject(handle, timeout);
        return result == WAIT_OBJECT_0;
    }
    if (type != FILE_TYPE_PIPE) return true;
    ULONGLONG deadline = GetTickCount64() + timeout;
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL)) {
            DWORD error = GetLastError();
            return error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED;
        }
        if (available > 0) return true;
        ULONGLONG now = GetTickCount64();
        if (timeout == 0 || now >= deadline) return false;
        DWORD remaining = (DWORD)(deadline - now);
        Sleep(remaining > 10 ? 10 : remaining);
    }
#else
    struct pollfd pending = {fd, POLLIN, 0};
    int timeout = timeout_ms > (size_t)INT_MAX ? INT_MAX : (int)timeout_ms;
    int result;
    do {
        result = poll(&pending, 1, timeout);
    } while (result < 0 && errno == EINTR);
    return result > 0 && (pending.revents & (POLLIN | POLLHUP | POLLERR)) != 0;
#endif
}

/* Optional terminal presentation hook. The observer brackets the entire write,
   including error paths, so a live display can serialize ordinary diagnostics. */
typedef void (*encore_io_write_observer)(int32_t, const char *, size_t, bool);
static _Atomic(encore_io_write_observer) g_io_write_observer = NULL;

void encore_io_set_write_observer(encore_io_write_observer observer) {
    atomic_store(&g_io_write_observer, observer);
}

static int32_t encore_io_write_raw(int32_t fd, encore_str value) {
    if (fd < 0) {
        return -1;
    }
    size_t len = encore_str_size(value);
    char *data = encore_str_data(value);
    if (len == 0) {
        return 0;
    }
    if (data == NULL) {
        return -1;
    }

    size_t offset = 0;
    while (offset < len) {
#ifdef _WIN32
        size_t remaining = len - offset;
        size_t request = remaining > UINT_MAX ? UINT_MAX : remaining;
        int written = _write(fd, data + offset, (unsigned int)request);
        if (written <= 0) {
            return -1;
        }
        offset += (size_t)written;
#else
        ssize_t written = write(fd, data + offset, len - offset);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (written == 0) {
            return -1;
        }
        offset += (size_t)written;
#endif
    }

    if (fd == 1) {
        fflush(stdout);
    } else if (fd == 2) {
        fflush(stderr);
    }
    return 0;
}

int32_t encore_io_write(int32_t fd, encore_str value) {
    encore_io_write_observer observer = atomic_load(&g_io_write_observer);
    const char *data = encore_str_data(value);
    size_t len = encore_str_size(value);
    if (observer != NULL && (fd == 1 || fd == 2)) observer(fd, data, len, true);
    int32_t result = encore_io_write_raw(fd, value);
    if (observer != NULL && (fd == 1 || fd == 2)) observer(fd, data, len, false);
    return result;
}

int32_t encore_proc_exit(int32_t code) {
    /* The Encore standard library also exports a function named `exit`.
       Calling libc's exit here can therefore bind back to the generated
       symbol and recurse forever. `_Exit` has no generated-name collision. */
    _Exit(code);
    return code;
}

int32_t encore_proc_run(encore_str command) {
    char *command_c = encore_to_cstr(command);
    if (command_c == NULL) {
        return -1;
    }

    int rc = system(command_c);
    free(command_c);
    if (rc == -1) {
        return -1;
    }
#ifdef _WIN32
    return rc;
#else
    if (WIFEXITED(rc)) {
        return WEXITSTATUS(rc);
    }
    if (WIFSIGNALED(rc)) {
        return 128 + WTERMSIG(rc);
    }
    return rc;
#endif
}

#ifdef _WIN32
#include "process_windows.h"
#endif

static int32_t encore_proc_run_args_impl(encore_str program, size_t raw_args, size_t args_len, const char *output_path) {
    encore_str *args = (encore_str *)(uintptr_t)raw_args;
    char *program_c = encore_to_cstr(program);
    if (program_c == NULL) return -1;
    char **argv = calloc(args_len + 2, sizeof(char *));
    if (argv == NULL) { free(program_c); return -1; }
    argv[0] = program_c;
    size_t converted = 0;
    for (; converted < args_len; converted += 1) {
        argv[converted + 1] = encore_to_cstr(args[converted]);
        if (argv[converted + 1] == NULL) break;
    }
    if (converted != args_len) {
        for (size_t index = 0; index <= converted; index += 1) free(argv[index]);
        free(argv);
        return -1;
    }

    int32_t result = -1;
#ifdef _WIN32
    if (output_path == NULL) {
        result = encore_windows_run(argv, "", INVALID_HANDLE_VALUE);
    } else {
        wchar_t *path = encore_windows_utf16(output_path);
        HANDLE output = path == NULL ? INVALID_HANDLE_VALUE : CreateFileW(path,
            GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, NULL);
        free(path);
        if (output != INVALID_HANDLE_VALUE) {
            result = encore_windows_run(argv, "", output);
            CloseHandle(output);
        }
    }
#else
    posix_spawn_file_actions_t actions;
    bool actions_initialized = posix_spawn_file_actions_init(&actions) == 0;
    bool actions_ready = actions_initialized;
    int output_fd = -1;
    if (actions_ready && output_path != NULL) {
        output_fd = open(output_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
        if (output_fd < 0 || posix_spawn_file_actions_adddup2(&actions, output_fd, STDOUT_FILENO) != 0 ||
            posix_spawn_file_actions_adddup2(&actions, output_fd, STDERR_FILENO) != 0 ||
            posix_spawn_file_actions_addclose(&actions, output_fd) != 0) actions_ready = false;
    }
    pid_t child = -1;
#ifdef __APPLE__
    char **envp = *_NSGetEnviron();
#else
    char **envp = environ;
#endif
    int spawn_status = actions_ready ? posix_spawnp(&child, program_c, &actions, NULL, argv, envp) : EINVAL;
    if (output_fd >= 0) close(output_fd);
    if (actions_initialized) posix_spawn_file_actions_destroy(&actions);
    if (spawn_status == 0 && child > 0) {
        int status = 0;
        if (waitpid(child, &status, 0) >= 0) {
            if (WIFEXITED(status)) result = WEXITSTATUS(status);
            else if (WIFSIGNALED(status)) result = 128 + WTERMSIG(status);
        }
    }
#endif
    for (size_t index = 0; index < args_len + 1; index += 1) free(argv[index]);
    free(argv);
    return result;
}

int32_t encore_proc_run_args_parts(encore_str program, size_t raw_args, size_t args_len) {
    return encore_proc_run_args_impl(program, raw_args, args_len, NULL);
}

int32_t encore_proc_run_args_capture_parts(encore_str program, size_t raw_args, size_t args_len, encore_str output_path) {
    char *output_c = encore_to_cstr(output_path);
    if (output_c == NULL) return -1;
    int32_t result = encore_proc_run_args_impl(program, raw_args, args_len, output_c);
    free(output_c);
    return result;
}

#ifdef _WIN32
#if defined(_MSC_VER)
__declspec(thread) static int32_t g_proc_output_status = -1;
#elif defined(_WIN32)
static _Thread_local int32_t g_proc_output_status = -1;
#else
static int32_t g_proc_output_status = -1;
#endif
#else
static _Thread_local int32_t g_proc_output_status = -1;
#endif

static void encore_proc_free_argv(char **argv, size_t args_len) {
    if (argv == NULL) return;
    for (size_t index = 0; index < args_len + 1; index += 1) free(argv[index]);
    free(argv);
}

static char **encore_proc_make_argv(encore_str program, size_t raw_args, size_t args_len) {
    encore_str *args = (encore_str *)(uintptr_t)raw_args;
    char **argv = calloc(args_len + 2, sizeof(char *));
    if (argv == NULL) return NULL;
    argv[0] = encore_to_cstr(program);
    if (argv[0] == NULL) { free(argv); return NULL; }
    for (size_t index = 0; index < args_len; index += 1) {
        argv[index + 1] = encore_to_cstr(args[index]);
        if (argv[index + 1] == NULL) {
            encore_proc_free_argv(argv, index);
            return NULL;
        }
    }
    return argv;
}

encore_str encore_proc_command_output_parts(encore_str program, size_t raw_args, size_t args_len, encore_str cwd) {
    g_proc_output_status = -1;
    char **argv = encore_proc_make_argv(program, raw_args, args_len);
    char *cwd_c = encore_to_cstr(cwd);
    if (argv == NULL || cwd_c == NULL) {
        encore_proc_free_argv(argv, args_len);
        free(cwd_c);
        return encore_empty_str();
    }

#ifdef _WIN32
    FILE *capture = encore_windows_capture_file();
    if (capture == NULL) {
        encore_proc_free_argv(argv, args_len);
        free(cwd_c);
        return encore_empty_str();
    }
    g_proc_output_status = encore_windows_capture(argv, cwd_c, capture);
    fseek(capture, 0, SEEK_END);
    long captured_size = ftell(capture);
    rewind(capture);
    char *buffer = captured_size > 0 ? malloc((size_t)captured_size + 1) : NULL;
    size_t used = buffer == NULL ? 0 : fread(buffer, 1, (size_t)captured_size, capture);
    fclose(capture);
#else
    int descriptors[2];
    if (pipe(descriptors) != 0) {
        encore_proc_free_argv(argv, args_len);
        free(cwd_c);
        return encore_empty_str();
    }
    pid_t child = fork();
    if (child == 0) {
        close(descriptors[0]);
        if (dup2(descriptors[1], STDOUT_FILENO) < 0 || dup2(descriptors[1], STDERR_FILENO) < 0) _Exit(126);
        close(descriptors[1]);
        if (cwd_c[0] != '\0' && chdir(cwd_c) != 0) _Exit(126);
        execvp(argv[0], argv);
        _Exit(127);
    }
    close(descriptors[1]);
    char *buffer = NULL;
    size_t used = 0, capacity = 0;
    if (child > 0) {
        char chunk[4096];
        ssize_t count = 0;
        while ((count = read(descriptors[0], chunk, sizeof(chunk))) > 0) {
            size_t required = used + (size_t)count + 1;
            if (required > capacity) {
                size_t next = capacity == 0 ? 4096 : capacity * 2;
                while (next < required) next *= 2;
                char *grown = realloc(buffer, next);
                if (grown == NULL) { free(buffer); buffer = NULL; used = 0; break; }
                buffer = grown; capacity = next;
            }
            memcpy(buffer + used, chunk, (size_t)count);
            used += (size_t)count;
        }
        int status = 0;
        if (waitpid(child, &status, 0) >= 0) {
            if (WIFEXITED(status)) g_proc_output_status = WEXITSTATUS(status);
            else if (WIFSIGNALED(status)) g_proc_output_status = 128 + WTERMSIG(status);
        }
    }
    close(descriptors[0]);
#endif
    encore_proc_free_argv(argv, args_len);
    free(cwd_c);
    if (buffer == NULL || used == 0) {
        free(buffer);
        return encore_empty_str();
    }
    buffer[used] = '\0';
    return encore_from_owned_buffer(buffer, used);
}

int32_t encore_proc_command_output_status(void) {
    return g_proc_output_status;
}

/* Compatibility with bootstrap objects emitted before Vec extern arguments
 * were lowered to scalar ABI parts. LLVM passes this aggregate in registers. */
int32_t encore_proc_run_args(encore_str program, encore_str *args, size_t len, size_t cap) {
    (void)cap;
    return encore_proc_run_args_parts(program, (size_t)(uintptr_t)args, len);
}

static size_t g_argc = 0;
static char **g_argv = NULL;

static void encore_free_args(void) {
    if (g_argv == NULL) {
        return;
    }
    for (size_t i = 0; i < g_argc; ++i) {
        free(g_argv[i]);
    }
    free(g_argv);
    g_argv = NULL;
    g_argc = 0;
}

static void encore_init_args_once(void) {
    atexit(encore_free_args);

#ifdef _WIN32
    /* Narrow CRT argv is encoded in the active ANSI code page. Read the
       original Unicode command line so CLI filters and paths retain UTF-8.
       Resolve Shell32 at runtime: published bootstrap seeds need no new
       linker flags to compile this platform runtime. */
    HMODULE shell = LoadLibraryExW(L"shell32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (shell == NULL) return;
    typedef LPWSTR *(WINAPI *command_line_args_fn)(LPCWSTR, int *);
    command_line_args_fn parse_args = (command_line_args_fn)GetProcAddress(shell, "CommandLineToArgvW");
    int argc = 0;
    LPWSTR *argv = parse_args == NULL ? NULL : parse_args(GetCommandLineW(), &argc);
    if (argc <= 0 || argv == NULL) {
        if (argv != NULL) LocalFree(argv);
        FreeLibrary(shell);
        return;
    }
    g_argc = (size_t)argc;
    g_argv = calloc(g_argc, sizeof(char *));
    if (g_argv == NULL) {
        g_argc = 0;
        LocalFree(argv);
        FreeLibrary(shell);
        return;
    }
    for (size_t i = 0; i < g_argc; ++i) {
        int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1, NULL, 0, NULL, NULL);
        if (bytes <= 0 || (g_argv[i] = malloc((size_t)bytes)) == NULL ||
            WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1, g_argv[i], bytes, NULL, NULL) != bytes) {
            encore_free_args();
            break;
        }
    }
    LocalFree(argv);
    FreeLibrary(shell);
    return;
#endif

#ifdef __APPLE__
    int argc = *_NSGetArgc();
    char **argv = *_NSGetArgv();
    if (argc <= 0 || argv == NULL) {
        return;
    }
    g_argc = (size_t)argc;
    g_argv = calloc(g_argc, sizeof(char *));
    if (g_argv == NULL) {
        g_argc = 0;
        return;
    }
    for (size_t i = 0; i < g_argc; ++i) {
        if (argv[i] != NULL) {
            g_argv[i] = strdup(argv[i]);
        }
    }
    return;
#endif

    FILE *file = encore_path_fopen("/proc/self/cmdline", "rb");
    if (file == NULL) {
        return;
    }
    size_t capacity = 256;
    size_t read_count = 0;
    char *buffer = malloc(capacity);
    if (buffer == NULL) {
        fclose(file);
        return;
    }

    while (true) {
        if (read_count == capacity) {
            size_t next_capacity = capacity * 2;
            char *next_buffer = realloc(buffer, next_capacity);
            if (next_buffer == NULL) {
                free(buffer);
                fclose(file);
                return;
            }
            buffer = next_buffer;
            capacity = next_capacity;
        }

        size_t chunk = fread(buffer + read_count, 1, capacity - read_count, file);
        read_count += chunk;
        if (chunk == 0) {
            break;
        }
    }
    fclose(file);
    if (read_count == 0) {
        free(buffer);
        return;
    }

    for (size_t i = 0; i < read_count; ++i) {
        if (buffer[i] == '\0') {
            g_argc += 1;
        }
    }
    if (g_argc == 0) {
        free(buffer);
        return;
    }

    g_argv = calloc(g_argc, sizeof(char *));
    if (g_argv == NULL) {
        g_argc = 0;
        free(buffer);
        return;
    }

    size_t arg_index = 0;
    size_t start = 0;
    for (size_t i = 0; i < read_count; ++i) {
        if (buffer[i] != '\0') {
            continue;
        }

        size_t len = i - start;
        char *arg = malloc(len + 1);
        if (arg == NULL) {
            start = i + 1;
            continue;
        }
        memcpy(arg, buffer + start, len);
        arg[len] = '\0';
        g_argv[arg_index++] = arg;
        start = i + 1;
    }

    free(buffer);
}

#ifdef _WIN32
static INIT_ONCE encore_args_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK encore_args_init_callback(PINIT_ONCE once, PVOID parameter, PVOID *context) {
    (void)once; (void)parameter; (void)context;
    encore_init_args_once();
    return TRUE;
}
static void encore_init_args(void) {
    (void)InitOnceExecuteOnce(&encore_args_once, encore_args_init_callback, NULL, NULL);
}
#else
static pthread_once_t encore_args_once = PTHREAD_ONCE_INIT;
static void encore_init_args(void) {
    (void)pthread_once(&encore_args_once, encore_init_args_once);
}
#endif

size_t encore_os_argc(void) {
    encore_init_args();
    return g_argc;
}

encore_str encore_os_argv(size_t index) {
    encore_init_args();
    if (index >= g_argc || g_argv == NULL || g_argv[index] == NULL) {
        return encore_empty_str();
    }
    return encore_from_cstr_copy(g_argv[index]);
}

encore_str encore_os_cwd(void) {
#ifdef _WIN32
    DWORD capacity = GetCurrentDirectoryW(0, NULL);
    if (capacity == 0) return encore_empty_str();
    wchar_t *wide = malloc((size_t)capacity * sizeof(*wide));
    if (wide == NULL) return encore_empty_str();
    DWORD length = GetCurrentDirectoryW(capacity, wide);
    char *text = length > 0 && length < capacity ? encore_windows_utf8(wide) : NULL;
    free(wide);
    if (text == NULL) return encore_empty_str();
    return encore_from_owned_buffer(text, strlen(text));
#else
    size_t size = 256;

    for (;;) {
        char *buffer = malloc(size);
        if (buffer == NULL) {
            return encore_empty_str();
        }

        char *cwd_result =
            getcwd(buffer, size);
        if (cwd_result != NULL) {
            size_t len = strlen(buffer);
            return encore_from_owned_buffer(buffer, len);
        }

        free(buffer);
        if (errno != ERANGE) {
            return encore_empty_str();
        }

        if (size > (SIZE_MAX / 2)) {
            return encore_empty_str();
        }
        size *= 2;
    }
#endif
}

encore_str encore_os_home_dir(void) {
#ifdef _WIN32
    const char *home = getenv("USERPROFILE");
    if (home == NULL || home[0] == '\0') {
        const char *drive = getenv("HOMEDRIVE");
        const char *path = getenv("HOMEPATH");
        if (drive != NULL && path != NULL) {
            size_t drive_len = strlen(drive);
            size_t path_len = strlen(path);
            char *buffer = malloc(drive_len + path_len + 1);
            if (buffer == NULL) {
                return encore_empty_str();
            }
            memcpy(buffer, drive, drive_len);
            memcpy(buffer + drive_len, path, path_len + 1);
            return encore_from_owned_buffer(buffer, drive_len + path_len);
        }
    }
#else
    const char *home = getenv("HOME");
#endif
    if (home == NULL || home[0] == '\0') {
        return encore_empty_str();
    }
    return encore_from_cstr_copy(home);
}

encore_str encore_os_arch(void) {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetNativeSystemInfo(&info);
    switch (info.wProcessorArchitecture) {
        case PROCESSOR_ARCHITECTURE_AMD64: return encore_from_cstr_copy("x86_64");
        case PROCESSOR_ARCHITECTURE_ARM64: return encore_from_cstr_copy("aarch64");
        case PROCESSOR_ARCHITECTURE_INTEL: return encore_from_cstr_copy("i686");
        case PROCESSOR_ARCHITECTURE_ARM: return encore_from_cstr_copy("arm");
        default: return encore_from_cstr_copy("unknown");
    }
#else
    struct utsname info;
    if (uname(&info) != 0) return encore_from_cstr_copy("unknown");
    if (strcmp(info.machine, "amd64") == 0) return encore_from_cstr_copy("x86_64");
    if (strcmp(info.machine, "arm64") == 0) return encore_from_cstr_copy("aarch64");
    return encore_from_cstr_copy(info.machine);
#endif
}

bool encore_os_hasenv(encore_str name) {
    char *name_c = encore_to_cstr(name);
    if (name_c == NULL) return false;
#ifdef _WIN32
    wchar_t *name_w = encore_windows_utf16(name_c);
    free(name_c);
    if (name_w == NULL) return false;
    SetLastError(ERROR_SUCCESS);
    DWORD required = GetEnvironmentVariableW(name_w, NULL, 0);
    DWORD error = GetLastError();
    free(name_w);
    return required != 0 || error == ERROR_SUCCESS;
#else
    bool present = getenv(name_c) != NULL;
    free(name_c);
    return present;
#endif
}

encore_str encore_os_getenv(encore_str name) {
    char *name_c = encore_to_cstr(name);
    if (name_c == NULL) return encore_empty_str();
#ifdef _WIN32
    wchar_t *name_w = encore_windows_utf16(name_c);
    free(name_c);
    if (name_w == NULL) return encore_empty_str();
    DWORD capacity = GetEnvironmentVariableW(name_w, NULL, 0);
    if (capacity == 0) { free(name_w); return encore_empty_str(); }
    wchar_t *wide = malloc((size_t)capacity * sizeof(wchar_t));
    if (wide == NULL) { free(name_w); return encore_empty_str(); }
    DWORD length = GetEnvironmentVariableW(name_w, wide, capacity);
    free(name_w);
    if (length == 0 || length >= capacity) { free(wide); return encore_empty_str(); }
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, (int)length, NULL, 0, NULL, NULL);
    if (bytes <= 0) { free(wide); return encore_empty_str(); }
    char *buffer = malloc((size_t)bytes + 1);
    if (buffer == NULL) { free(wide); return encore_empty_str(); }
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, (int)length, buffer, bytes, NULL, NULL) != bytes) {
        free(wide); free(buffer); return encore_empty_str();
    }
    free(wide);
    buffer[bytes] = '\0';
    return encore_from_owned_buffer(buffer, (size_t)bytes);
#else
    const char *value = getenv(name_c);
    free(name_c);
    if (value == NULL || value[0] == '\0') return encore_empty_str();
    return encore_from_cstr_copy(value);
#endif
}

bool encore_os_setenv(encore_str name, encore_str value) {
    size_t name_len = encore_str_size(name), value_len = encore_str_size(value);
    if (name_len == 0 || memchr(encore_str_data(name), '=', name_len) != NULL ||
        memchr(encore_str_data(name), '\0', name_len) != NULL ||
        memchr(encore_str_data(value), '\0', value_len) != NULL) return false;
    char *name_c = encore_to_cstr(name), *value_c = encore_to_cstr(value);
    if (name_c == NULL || value_c == NULL) { free(name_c); free(value_c); return false; }
#ifdef _WIN32
    wchar_t *name_w = encore_windows_utf16(name_c), *value_w = encore_windows_utf16(value_c);
    bool success = name_w != NULL && value_w != NULL;
    // Keep the CRT in sync for native libraries. The CRT removes empty values;
    // restore their presence in the OS environment used by env() and children.
    if (success) success = _wputenv_s(name_w, value_w) == 0;
    if (success) success = SetEnvironmentVariableW(name_w, value_w) != 0;
    free(name_w); free(value_w);
#else
    bool success = setenv(name_c, value_c, 1) == 0;
#endif
    free(name_c); free(value_c);
    return success;
}

encore_str encore_os_executable_path(void) {
    char executable[PATH_MAX];
#ifdef _WIN32
    (void)executable;
    for (DWORD capacity = 256; capacity <= 32768; capacity *= 2) {
        wchar_t *wide = malloc((size_t)capacity * sizeof(*wide));
        if (wide == NULL) return encore_empty_str();
        DWORD written = GetModuleFileNameW(NULL, wide, capacity);
        char *text = written > 0 && written < capacity ? encore_windows_utf8(wide) : NULL;
        free(wide);
        if (text != NULL) return encore_from_owned_buffer(text, strlen(text));
        if (written == 0) break;
    }
    return encore_empty_str();
#elif defined(__APPLE__)
    uint32_t capacity = (uint32_t)sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity) != 0) return encore_empty_str();
    char resolved[PATH_MAX];
    if (realpath(executable, resolved) != NULL) return encore_from_cstr_copy(resolved);
    return encore_from_cstr_copy(executable);
#else
    ssize_t written = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (written <= 0) return encore_empty_str();
    executable[written] = '\0';
    return encore_from_cstr_copy(executable);
#endif
}

encore_str encore_fs_read_file(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) {
        return encore_empty_str();
    }

    FILE *file = encore_path_fopen(path_c, "rb");
    free(path_c);
    if (file == NULL) {
        return encore_empty_str();
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return encore_empty_str();
    }
    long length = ftell(file);
    if (length < 0) {
        fclose(file);
        return encore_empty_str();
    }
    rewind(file);

    char *buffer = malloc((size_t)length + 1);
    if (buffer == NULL) {
        fclose(file);
        return encore_empty_str();
    }

    size_t read_count = fread(buffer, 1, (size_t)length, file);
    fclose(file);
    return encore_from_owned_buffer(buffer, read_count);
}

int32_t encore_fs_write_file(encore_str path, encore_str contents) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) {
        return -1;
    }

    FILE *file = encore_path_fopen(path_c, "wb");
    free(path_c);
    if (file == NULL) {
        return -1;
    }

    size_t contents_len = encore_str_size(contents);
    char *contents_data = encore_str_data(contents);
    size_t written = fwrite(contents_data, 1, contents_len, file);
    fclose(file);
    return written == contents_len ? 0 : -1;
}

int32_t encore_fs_write_file_atomic(encore_str path, encore_str contents) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) return -1;
    size_t path_len = strlen(path_c);
    if (path_len > SIZE_MAX - 32) { free(path_c); return -1; }
    char *temporary_c = malloc(path_len + 32);
    if (temporary_c == NULL) { free(path_c); return -1; }
    memcpy(temporary_c, path_c, path_len);
#ifdef _WIN32
    int temporary_fd = -1;
    unsigned long process_id = GetCurrentProcessId();
    for (unsigned int attempt = 0; attempt < 100 && temporary_fd < 0; ++attempt) {
        snprintf(temporary_c + path_len, 32, ".tmp.%lu.%u", process_id, attempt);
        temporary_fd = encore_windows_open_exclusive(temporary_c);
    }
    FILE *file = temporary_fd < 0 ? NULL : _fdopen(temporary_fd, "wb");
#else
    memcpy(temporary_c + path_len, ".tmp.XXXXXX", 12);
    int temporary_fd = mkstemp(temporary_c);
    FILE *file = temporary_fd < 0 ? NULL : fdopen(temporary_fd, "wb");
#endif
    if (file == NULL) {
        if (temporary_fd >= 0) {
#ifdef _WIN32
            _close(temporary_fd);
#else
            close(temporary_fd);
#endif
            encore_path_remove(temporary_c);
        }
        free(temporary_c);
        free(path_c);
        return -1;
    }
    size_t contents_len = encore_str_size(contents);
    char *contents_data = encore_str_data(contents);
    size_t written = fwrite(contents_data, 1, contents_len, file);
    int close_status = fclose(file);
    int32_t status = written == contents_len && close_status == 0 ? 0 : -1;
    if (status == 0) {
#ifdef _WIN32
        if (encore_windows_move(temporary_c, path_c,
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) status = -1;
#else
        if (rename(temporary_c, path_c) != 0) status = -1;
#endif
    }
    if (status != 0) encore_path_remove(temporary_c);
    free(temporary_c);
    free(path_c);
    return status;
}

#ifndef ENCORE_SEPARATE_HASH_RUNTIME
#include "runtime.hash.c"
#endif

int32_t encore_fs_status(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) {
        return -1;
    }

#ifdef _WIN32
    int32_t result = encore_windows_attributes(path_c) != INVALID_FILE_ATTRIBUTES ? 0 : -1;
#else
    struct stat st;
    int32_t result = stat(path_c, &st) == 0 ? 0 : -1;
#endif
    free(path_c);
    return result;
}

bool encore_fs_is_directory(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) return false;
#ifdef _WIN32
    DWORD attributes = encore_windows_attributes(path_c);
    bool result = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    bool result = stat(path_c, &st) == 0 && S_ISDIR(st.st_mode);
#endif
    free(path_c);
    return result;
}

int32_t encore_fs_remove_file(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) {
        return -1;
    }

    int result = encore_path_remove(path_c);
    free(path_c);
    return result == 0 ? 0 : -1;
}

int32_t encore_fs_copy_file(encore_str source, encore_str destination) {
    char *source_c = encore_to_cstr(source);
    char *destination_c = encore_to_cstr(destination);
    if (source_c == NULL || destination_c == NULL) { free(source_c); free(destination_c); return -1; }
    FILE *input = encore_path_fopen(source_c, "rb");
    free(source_c);
    if (input == NULL) { free(destination_c); return -1; }

    size_t destination_len = strlen(destination_c);
    if (destination_len > SIZE_MAX - 32) { fclose(input); free(destination_c); return -1; }
    char *temporary_c = malloc(destination_len + 32);
    if (temporary_c == NULL) { fclose(input); free(destination_c); return -1; }
    /* Keep the temporary beside the destination, but do not append to its
     * basename: content-addressed names can already approach MAX_PATH or
     * NAME_MAX before the atomic-copy suffix is added. */
    size_t directory_len = 0;
#ifdef _WIN32
    /* Preserve drive-relative destinations such as C:archive.erlib too. */
    if (destination_len >= 2 && destination_c[1] == ':') directory_len = 2;
#endif
    for (size_t i = 0; i < destination_len; ++i) {
        if (destination_c[i] == '/'
#ifdef _WIN32
            || destination_c[i] == '\\'
#endif
        ) directory_len = i + 1;
    }
    memcpy(temporary_c, destination_c, directory_len);
#ifdef _WIN32
    int temporary_fd = -1;
    unsigned long process_id = GetCurrentProcessId();
    for (unsigned int attempt = 0; attempt < 100 && temporary_fd < 0; ++attempt) {
        snprintf(temporary_c + directory_len, destination_len + 32 - directory_len,
                 ".encore-copy.%lu.%u", process_id, attempt);
        temporary_fd = encore_windows_open_exclusive(temporary_c);
    }
#else
    memcpy(temporary_c + directory_len, ".encore-copy.XXXXXX", sizeof(".encore-copy.XXXXXX"));
    int temporary_fd = mkstemp(temporary_c);
#endif
#ifdef _WIN32
    FILE *output = temporary_fd < 0 ? NULL : _fdopen(temporary_fd, "wb");
#else
    FILE *output = temporary_fd < 0 ? NULL : fdopen(temporary_fd, "wb");
#endif
    if (output == NULL) {
        if (temporary_fd >= 0) {
#ifdef _WIN32
            _close(temporary_fd);
#else
            close(temporary_fd);
#endif
            encore_path_remove(temporary_c);
        }
        fclose(input);
        free(temporary_c);
        free(destination_c);
        return -1;
    }
    char buffer[65536];
    int32_t status = 0;
    for (;;) {
        size_t count = fread(buffer, 1, sizeof(buffer), input);
        if (count > 0 && fwrite(buffer, 1, count, output) != count) { status = -1; break; }
        if (count < sizeof(buffer)) { if (ferror(input)) status = -1; break; }
    }
    if (fclose(input) != 0 || fclose(output) != 0) status = -1;
    if (status == 0) {
#ifdef _WIN32
        if (encore_windows_move(temporary_c, destination_c,
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) status = -1;
#else
        if (rename(temporary_c, destination_c) != 0) status = -1;
#endif
    }
    if (status != 0) encore_path_remove(temporary_c);
    free(temporary_c);
    free(destination_c);
    return status;
}

int32_t encore_fs_set_executable(encore_str path) {
#ifdef _WIN32
    (void)path;
    return 0;
#else
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) return -1;
    struct stat info;
    int32_t status = stat(path_c, &info) == 0 && chmod(path_c, info.st_mode | S_IXUSR | S_IXGRP | S_IXOTH) == 0 ? 0 : -1;
    free(path_c);
    return status;
#endif
}

int32_t encore_fs_mkdir(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) {
        return -1;
    }

    int rc =
#ifdef _WIN32
        encore_windows_mkdir(path_c);
#else
        mkdirat(AT_FDCWD, path_c, 0755);
#endif
    int32_t status = (rc == 0 || errno == EEXIST) ? 0 : -1;
    free(path_c);
    return status;
}

int32_t encore_fs_mkdir_all(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL || path_c[0] == '\0') { free(path_c); return -1; }
    size_t len = strlen(path_c);
    for (size_t index = 1; index <= len; index += 1) {
        bool boundary = index == len || path_c[index] == '/' || path_c[index] == '\\';
        if (!boundary) continue;
#ifdef _WIN32
        if (index == 2 && path_c[1] == ':') continue;
#endif
        char saved = path_c[index];
        path_c[index] = '\0';
        if (path_c[0] != '\0') {
            int rc =
#ifdef _WIN32
                encore_windows_mkdir(path_c);
#else
                mkdirat(AT_FDCWD, path_c, 0755);
#endif
            if (rc != 0 && errno != EEXIST) { free(path_c); return -1; }
        }
        path_c[index] = saved;
    }
    free(path_c);
    return 0;
}

static bool encore_append_dir_entry(char **buffer, size_t *cap, size_t *len, const char *name) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return true;
    }

    size_t name_len = strlen(name);
    size_t need = *len + name_len + 1;
    if (need > *cap) {
        size_t next_cap = *cap;
        while (need > next_cap) {
            if (next_cap > (SIZE_MAX / 2)) {
                return false;
            }
            next_cap *= 2;
        }
        char *next = realloc(*buffer, next_cap + 1);
        if (next == NULL) {
            return false;
        }
        *buffer = next;
        *cap = next_cap;
    }

    memcpy(*buffer + *len, name, name_len);
    *len += name_len;
    (*buffer)[(*len)++] = '\n';
    return true;
}

encore_str encore_fs_read_dir(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) {
        return encore_empty_str();
    }

#ifdef _WIN32
    size_t path_len = strlen(path_c);
    const char *suffix = (path_len > 0 && (path_c[path_len - 1] == '\\' || path_c[path_len - 1] == '/')) ? "*" : "\\*";
    char *pattern = malloc(path_len + strlen(suffix) + 1);
    if (pattern == NULL) {
        free(path_c);
        return encore_empty_str();
    }
    strcpy(pattern, path_c);
    strcat(pattern, suffix);
    free(path_c);

    wchar_t *wide_pattern = encore_windows_utf16(pattern);
    WIN32_FIND_DATAW data;
    HANDLE handle = wide_pattern == NULL ? INVALID_HANDLE_VALUE : FindFirstFileW(wide_pattern, &data);
    free(wide_pattern);
    free(pattern);
    if (handle == INVALID_HANDLE_VALUE) {
        return encore_empty_str();
    }
#else
    DIR *dir = opendir(path_c);
    free(path_c);
    if (dir == NULL) {
        return encore_empty_str();
    }
#endif

    size_t cap = 256;
    size_t len = 0;
    char *buffer = malloc(cap + 1);
    if (buffer == NULL) {
#ifdef _WIN32
        FindClose(handle);
#else
        closedir(dir);
#endif
        return encore_empty_str();
    }

#ifdef _WIN32
    do {
        char *name = encore_windows_utf8(data.cFileName);
        bool appended = name != NULL && encore_append_dir_entry(&buffer, &cap, &len, name);
        free(name);
        if (!appended) {
            free(buffer);
            FindClose(handle);
            return encore_empty_str();
        }
    } while (FindNextFileW(handle, &data));
    FindClose(handle);
#else
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (!encore_append_dir_entry(&buffer, &cap, &len, entry->d_name)) {
            free(buffer);
            closedir(dir);
            return encore_empty_str();
        }
    }
    closedir(dir);
#endif

    if (len > 0 && buffer[len - 1] == '\n') {
        len -= 1;
    }
    return encore_from_owned_buffer(buffer, len);
}

#ifdef _WIN32
static int encore_remove_tree_w(const wchar_t *path) {
    DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : -1;
    }
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
        return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 ? (RemoveDirectoryW(path) ? 0 : -1)
                                                           : (DeleteFileW(path) ? 0 : -1);
    }
    size_t length = wcslen(path);
    wchar_t *pattern = malloc((length + 3) * sizeof(*pattern));
    if (pattern == NULL) return -1;
    swprintf(pattern, length + 3, L"%ls\\*", path);
    WIN32_FIND_DATAW data;
    HANDLE search = FindFirstFileW(pattern, &data);
    free(pattern);
    if (search != INVALID_HANDLE_VALUE) {
        int status = 0;
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
            size_t capacity = length + wcslen(data.cFileName) + 2;
            wchar_t *child = malloc(capacity * sizeof(*child));
            if (child == NULL) { status = -1; break; }
            swprintf(child, capacity, L"%ls\\%ls", path, data.cFileName);
            status = encore_remove_tree_w(child);
            free(child);
            if (status != 0) break;
        } while (FindNextFileW(search, &data));
        if (status == 0 && GetLastError() != ERROR_NO_MORE_FILES) status = -1;
        FindClose(search);
        if (status != 0) return -1;
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) return -1;
    SetFileAttributesW(path, FILE_ATTRIBUTE_NORMAL);
    return RemoveDirectoryW(path) ? 0 : -1;
}
#endif

static int encore_remove_tree_c(const char *path) {
#ifdef _WIN32
    wchar_t *wide = encore_windows_utf16(path);
    if (wide == NULL) return -1;
    int status = encore_remove_tree_w(wide);
    free(wide);
    return status;
#else
    struct stat info;
    if (lstat(path, &info) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(info.st_mode) || S_ISLNK(info.st_mode)) return unlink(path) == 0 ? 0 : -1;
    DIR *directory = opendir(path);
    if (directory == NULL) return -1;
    struct dirent *entry;
    int status = 0;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        size_t child_length = strlen(path) + strlen(entry->d_name) + 2;
        char *child = malloc(child_length);
        if (child == NULL) { status = -1; break; }
        snprintf(child, child_length, "%s/%s", path, entry->d_name);
        if (encore_remove_tree_c(child) != 0) status = -1;
        free(child);
        if (status != 0) break;
    }
    closedir(directory);
    if (status != 0) return -1;
    return rmdir(path) == 0 ? 0 : -1;
#endif
}

int32_t encore_fs_remove_dir_all(encore_str path) {
    char *path_c = encore_to_cstr(path);
    if (path_c == NULL) return -1;
    int32_t status = encore_remove_tree_c(path_c);
    free(path_c);
    return status;
}

static int encore_move_path_c(const char *source, const char *destination) {
#ifdef _WIN32
    return encore_windows_move(source, destination, MOVEFILE_WRITE_THROUGH);
#else
    return rename(source, destination) == 0 ? 0 : -1;
#endif
}

static int encore_replace_installation_c(const char *staged, const char *root) {
    size_t backup_length = strlen(root) + 19;
    char *backup = malloc(backup_length);
    if (backup == NULL) return -1;
    snprintf(backup, backup_length, "%s.previous", root);
    if (encore_remove_tree_c(backup) != 0) { free(backup); return -1; }
    if (encore_move_path_c(root, backup) != 0) { free(backup); return -1; }
    if (encore_move_path_c(staged, root) != 0) {
        encore_move_path_c(backup, root);
        free(backup);
        return -1;
    }
    (void)encore_remove_tree_c(backup);
    free(backup);
    return 0;
}

#ifdef _WIN32
static bool encore_windows_safe_argument(const char *value) {
    return value != NULL && strchr(value, '"') == NULL && strchr(value, '\r') == NULL && strchr(value, '\n') == NULL;
}

static char *encore_windows_update_command(const char *helper, DWORD parent, const char *staged,
                                           const char *root, const char *workspace) {
    if (!encore_windows_safe_argument(helper) || !encore_windows_safe_argument(staged) ||
        !encore_windows_safe_argument(root) || !encore_windows_safe_argument(workspace)) return NULL;
    size_t capacity = strlen(helper) * 2 + strlen(staged) * 2 + strlen(root) * 2 + strlen(workspace) * 2 + 160;
    char *command = malloc(capacity);
    if (command == NULL) return NULL;
    snprintf(command, capacity, "\"%s\" __self_update_apply %lu \"%s\" \"%s\" \"%s\" \"%s\"",
             helper, (unsigned long)parent, staged, root, workspace, helper);
    return command;
}
#endif

int32_t encore_self_update_commit(encore_str staged_root, encore_str install_root,
                                  encore_str new_executable, encore_str workspace) {
    char *staged = encore_to_cstr(staged_root);
    char *root = encore_to_cstr(install_root);
    char *new_binary = encore_to_cstr(new_executable);
    char *work = encore_to_cstr(workspace);
    if (staged == NULL || root == NULL || new_binary == NULL || work == NULL) {
        free(staged); free(root); free(new_binary); free(work); return -1;
    }
#ifdef _WIN32
    size_t helper_length = strlen(root) + 40;
    char *helper = malloc(helper_length);
    if (helper == NULL) { free(staged); free(root); free(new_binary); free(work); return -1; }
    snprintf(helper, helper_length, "%s.update-helper-%lu.exe", root, (unsigned long)GetCurrentProcessId());
    encore_str source_value = encore_from_cstr_copy(new_binary);
    encore_str helper_value = encore_from_cstr_copy(helper);
    if (encore_fs_copy_file(source_value, helper_value) != 0) {
        free(helper); free(staged); free(root); free(new_binary); free(work); return -1;
    }
    char *command = encore_windows_update_command(helper, GetCurrentProcessId(), staged, root, work);
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    memset(&startup, 0, sizeof(startup)); startup.cb = sizeof(startup);
    memset(&process, 0, sizeof(process));
    BOOL started = command != NULL && CreateProcessA(helper, command, NULL, NULL, FALSE,
                                                      CREATE_NO_WINDOW | DETACHED_PROCESS,
                                                      NULL, NULL, &startup, &process);
    if (started) { CloseHandle(process.hThread); CloseHandle(process.hProcess); }
    free(command); free(helper); free(staged); free(root); free(new_binary); free(work);
    return started ? 1 : -1;
#else
    int32_t status = encore_replace_installation_c(staged, root);
    if (status == 0) encore_remove_tree_c(work);
    free(staged); free(root); free(new_binary); free(work);
    return status;
#endif
}

int32_t encore_self_update_apply(size_t parent_pid, encore_str staged_root, encore_str install_root,
                                 encore_str workspace, encore_str helper_path) {
#ifdef _WIN32
    HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)parent_pid);
    if (parent != NULL) { WaitForSingleObject(parent, INFINITE); CloseHandle(parent); }
    char *staged = encore_to_cstr(staged_root);
    char *root = encore_to_cstr(install_root);
    char *work = encore_to_cstr(workspace);
    char *helper = encore_to_cstr(helper_path);
    if (staged == NULL || root == NULL || work == NULL || helper == NULL) {
        free(staged); free(root); free(work); free(helper); return -1;
    }
    int32_t status = encore_replace_installation_c(staged, root);
    if (status == 0) encore_remove_tree_c(work);
    MoveFileExA(helper, NULL, MOVEFILE_DELAY_UNTIL_REBOOT);
    free(staged); free(root); free(work); free(helper);
    return status;
#else
    (void)parent_pid; (void)staged_root; (void)install_root; (void)workspace; (void)helper_path;
    return -1;
#endif
}
