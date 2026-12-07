# System-call reference

Every operation the dispatcher can perform, the API it calls, and the system calls the kernel is expected to see. "Expected" is not "observed": `voice-trace` reports what strace actually saw, and VoiceOS only claims a kernel transition when the trace confirms it.

All file paths are workspace-relative and resolved with
`openat2(workspace_fd, path, {flags, mode, RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_SYMLINKS})`
(Linux ≥ 5.6; on older kernels only single-component names are accepted, with `openat(…, O_NOFOLLOW)`). Parent directories are opened the same way and the final step uses the `*at()` call on that fd.

## Filesystem (`src/syscall/workspace.cpp`)

| Intent | Level | API | Kernel calls (x86-64) | Notes |
|---|---|---|---|---|
| LIST_FILES / LIST_DIRECTORY | 0 | `openat2(O_RDONLY\|O_DIRECTORY)` + `getdents64` | openat2, getdents64, close | at most 200 entries returned, total reported |
| CREATE_DIRECTORY | 1 | `mkdirat(parent_fd, leaf, 0755)` | fcntl(F_DUPFD_CLOEXEC) or openat2, mkdirat, close | `EEXIST` propagated |
| CREATE_FILE | 1 | `openat2(O_CREAT\|O_EXCL)` | openat2, close | never clobbers |
| READ_FILE | 0 | `openat2(O_RDONLY\|O_NOFOLLOW)` + `fstat` + `read` loop | openat2, fstat/newfstatat, read, close | ≤ `max_read_bytes` (4096); short reads handled; binary content not spoken |
| APPEND_FILE | 1 | `openat2(O_APPEND)` + `write` loop + `fdatasync` | openat2, fstat, write, fdatasync, close | |
| WRITE_FILE | 2 | `openat2(O_TRUNC)` + `write` loop + `fdatasync` | as above | overwrite = level 2 |
| RENAME_FILE | 1 | `renameat2(…, RENAME_NOREPLACE)` | openat2/fcntl ×2, renameat2 | refuses to replace an existing target |
| FILE_INFO | 0 | `fstatat(AT_SYMLINK_NOFOLLOW)` | newfstatat | symlinks reported, not followed |
| DELETE_FILE | 2 | `unlinkat(parent_fd, leaf, 0)` | unlinkat | non-recursive |
| DELETE_DIRECTORY | 2 | `unlinkat(…, AT_REMOVEDIR)` | unlinkat | empty directories only |
| GET_DISK_USAGE | 0 | `fstatfs(workspace_fd)` | fstatfs | |

`EINTR` is retried; short reads/writes loop until done or EOF; a short read at EOF is not an error. Every result carries `request_id, operation, api, status, return_value, errno, error, duration_us, data`.

## Processes (`src/syscall/sysops.cpp`)

| Intent | Level | API | Notes |
|---|---|---|---|
| LIST_PROCESSES | 0 | `/proc` enumeration (`getdents64`, `openat`, `read`) | marks processes owned by the caller |
| GET_PROCESS_ID | 0 | `getpid()`, `getppid()` | |
| LAUNCH_APP | 1 | `posix_spawn()` | executable must be in `policy.toml [applications]`, absolute, regular, executable, not world-writable; argv = `{path}` only; stdio → /dev/null; new session |
| STOP_APP | 2 | `pidfd_open()` + `pidfd_send_signal(SIGTERM)` | only processes owned by the caller whose `/proc/<pid>/exe` is the allowlisted path; executable and start time re-checked through the pidfd before signalling (no PID-reuse races) |

## System information

| Intent | API |
|---|---|
| GET_SYSTEM_INFO | `uname()` |
| GET_MEMORY_USAGE | `sysinfo()` + `/proc/meminfo` (MemAvailable) |
| GET_PROCESSOR_INFO | `sched_getaffinity()`, `sysconf(_SC_NPROCESSORS_ONLN)`, `/proc/cpuinfo`, `getrusage()` |
| GET_USER_IDS | `getuid()`, `getgid()`, `geteuid()` |
| GET_UPTIME | `clock_gettime(CLOCK_BOOTTIME)` |

## Power and session (systemd-logind over D-Bus)

| Intent | Level | Call | Authorization |
|---|---|---|---|
| LOCK_SESSION | 1 | `org.freedesktop.login1.Manager.LockSession(s)` for the caller's active sessions | own sessions |
| SUSPEND | 2 | `Manager.Suspend(b interactive)` | polkit |
| SHUTDOWN | 3 | `Manager.PowerOff(b interactive)` | refused on the voice path; `voicectl power off` (interactive=true → polkit may prompt) |
| RESTART | 3 | `Manager.Reboot(b interactive)` | as above |

## Laboratory (`voice-lab`, sandboxed)

| Intent | Experiment | Expected kernel calls |
|---|---|---|
| LAB_TEST_GETPID | `getpid()` | getpid |
| LAB_TEST_UNAME | `uname()` | uname |
| LAB_TEST_SYSINFO | `sysinfo()` | sysinfo |
| LAB_TEST_MKDIR | `mkdirat()` | mkdirat |
| LAB_TEST_READ | `openat()+read()+close()` | openat, read, close |
| LAB_TEST_WRITE | `openat(O_CREAT)+write()+close()` | openat, write, close |
| LAB_TEST_SPAWN | `posix_spawn(/bin/true)+waitpid()` | clone3/clone/vfork, execve, wait4 |
| LAB_TEST_MMAP | anonymous `mmap` 4 MiB, touch pages, `munmap` | mmap, munmap (page faults are *not* syscalls; counted via getrusage) |
| LAB_TEST_PIPE | `pipe2+write+read` | pipe2, write, read, close |
| LAB_TEST_IPC | `socketpair(AF_UNIX, SOCK_SEQPACKET)+send+recv` | socketpair, sendto, recvfrom |
| LAB_TEST_SHM | `memfd_create+ftruncate+mmap(MAP_SHARED)` | memfd_create, ftruncate, mmap, munmap |
| LAB_TEST_THREADS | pthread + mutex/condvar | clone3, futex |
| LAB_TEST_CTXSW | 2000 pipe ping-pong round trips between threads | read, write (+ context-switch counts from getrusage) |
| LAB_TEST_SCHED | 200 × `clock_nanosleep(1 ms)` wake-up latency | clock_nanosleep |
| LAB_TEST_CLOCK | `clock_gettime(CLOCK_MONOTONIC)` | **none expected** — served by the vDSO |

No experiment takes a syscall number or raw arguments from speech.

## Observing it

```bash
# speech → intent → lab experiment under strace, correlated by request id
voice-trace lab --wav test-directory-creation.wav --config /etc/voiceos --out trace.jsonl
# speech → intent → a private traced dispatcher instance → real workspace operation
voice-trace dispatch --wav create-projects.wav --config /etc/voiceos
# tracing overhead: same experiment with and without strace
voice-trace overhead --test getpid --runs 30
```

Correlation works by marker writes: the traced process writes `VOICEOS-LAB BEGIN <request_id> <test>` (or `VOICEOS-DISPATCH …`) to `/dev/null` before the operation and `… END <request_id>` after it; `voice-trace` attributes the system calls between the two markers to the request. Each record has `request_id, recognized_text, intent, process_id, thread_id, api_name, syscall_name, timestamp, duration, return_value, errno`.

Tracing needs `ptrace` permission over the traced child (strace runs it as its own child, so the default Yama `ptrace_scope=1` is sufficient). It is only used in experimental mode; `voiced` is never traced and never granted tracing privileges.
