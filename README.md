# fswatchd

A simple Linux daemon that periodically scans a directory tree and logs file system changes based on `mtime`.  
It supports runtime configuration reload via `SIGHUP` and graceful shutdown via `SIGTERM`.

## Features

- Runs as a **daemon** (or in foreground with `-f` for debugging)
- Recursively watches a configured directory
- Detects:
  - new files and directories
  - modified files (by `st_mtime`)
  - deleted files and directories
- Logs to **syslog** and optionally to a log file
- Reloads configuration on **`SIGHUP`**
- Shuts down gracefully on **`SIGTERM`**

---

## Build

Requirements: a POSIX-compatible system and `gcc` (or any C11 compiler).

```bash
gcc -std=c11 -Wall -Wextra -O2 fswatchd.c -o fswatchd
```

## Configuration

By default, `fswatchd` uses:

```text
/etc/fswatchd.conf
```

You can override this with `-c PATH`.

Config format (`key=value`):

```ini
watch_dir=/path/to/watch
interval=5
log_file=/path/to/fswatchd.log
```

- `watch_dir` – root directory to watch (required)
- `interval` – polling interval in seconds (≥ 1)
- `log_file` – optional log file path
  - if omitted or empty, only syslog is used

Lines starting with # are comments.

> **Note:** In daemon mode the working directory is `/`, so using an absolute config path (e.g. `/etc/fswatchd.conf`) is recommended.

## Usage

Foreground (for testing):

```bash
./fswatchd -f -c /path/to/fswatchd.conf
```

Daemon mode:

```bash
./fswatchd -c /path/to/fswatchd.conf
```

## How it works

1. **Initial scan**

    On the first successful scan of `watch_dir`, fswatchd:

    - recursively walks the directory tree
    - builds an internal snapshot of all regular files and directories
    - does not log any events yet (this is the baseline)

2. **Subsequent scans**

    Every `interval` seconds it:

    - rescans `watch_dir`
    - builds a new snapshot
    - compares it with the previous snapshot and logs:
      - `NEW FILE` / `NEW DIR` – present only in the new snapshot
      - `DELETED FILE` / `DELETED DIR` – present only in the old snapshot
      - `MODIFIED FILE` – same path, different `mtime`

Directories are only reported as `NEW DIR` / `DELETED DIR`, not as “modified”.

If scanning fails (e.g. `opendir` error), fswatchd logs a warning and keeps the previous snapshot.

## Signals

### `SIGHUP` – reload config

On `SIGHUP` the daemon:

- reloads the config file
- logs which fields changed (`watch_dir`, `interval`, `log_file`)
- applies changes:
  - if `watch_dir` changed, the old snapshot is dropped and the next successful scan of the new directory becomes a new baseline
  - if `interval` changed, the new value is used from the next loop
  - if `log_file` changed, the log file is reopened
  
If reload fails, fswatchd logs an error and continues with the previous settings.

### `SIGTERM` – graceful shutdown

On `SIGTERM`, fswatchd:

- sets a termination flag
- exits the main loop at the next safe point
- logs a final message
- frees resources and exits cleanly