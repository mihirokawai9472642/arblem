# Build and test

## Toolchain

Arblem builds inside the Debian 13 (Trixie) development container defined by
`Dockerfile` and `compose.yaml`, using the LLVM toolchain and QEMU without a
separate RISC-V cross-compiler package (`clang --target=riscv64-unknown-elf`
targets RISC-V directly). See the [README](../README.md#getting-started) for tool
versions and container startup.

| Flag                           | Why                                                                 |
|--------------------------------|---------------------------------------------------------------------|
| `--target=riscv64-unknown-elf` | Bare-metal RISC-V, no operating system                              |
| `-march=rv64gc -mabi=lp64d`    | RV64GC instruction set with the 64-bit hard-float LP64D ABI         |
| `-mcmodel=medany`              | Address globals relative to `pc`, so code and data can be linked anywhere (`0x80200000` for the kernel, `0x40000000` for programs) |
| `-std=c17 -ffreestanding`      | C17 without a hosted C library (`CFLAGS` only; the compiler must not assume libc) |
| `-g`                           | Emit DWARF debug information for LLDB and source-level disassembly  |
| `-Iinc`                        | Shared headers                                                      |
| `-MMD -MP`                     | Write dependency files so header changes trigger rebuilds           |
| `-MJ $@.json`                  | Write a compilation database fragment next to each object file      |

## Makefile

All output goes to `build/`, mirroring the source tree: `kernel/trap.S`
becomes `build/kernel/trap.S.o`.

```
lib/*.c ──────────────┬───────────────────────────────────────┐
                      v                                       v
user/start.c + user/<name>.c ──> build/user/<name>.elf        │
                                        │                     │
tools/mkfs.c ──> build/mkfs ────────────┴──> build/disk.img   v
                                                        build/kernel.elf
kernel/*.c, kernel/*.S ───────────────────────────────────────┘
```

- `build/mkfs` is built natively with `HOSTFLAGS` (using the host C library)
  and packs every `build/user/<name>.elf` into the 2 MiB filesystem image
  `build/disk.img` (or `build/test.img` for `make test`).
- `build/kernel.elf` contains no user ELFs; changing a user program only
  rebuilds that ELF and the disk image.
- Each user ELF file is `start.c.o`, the program's own object, and the `lib/`
  objects, linked with `user/linker.ld`.
- `build/compile_commands.json` joins the `.o.json` fragments emitted for
  `KERNEL_OBJS`, `LIB_OBJS`, `USER_OBJS`, and `TOOL_OBJS` (`tools/mkfs.c`), so
  `clangd` and `clang-tidy` read the exact compiler flags from the `Makefile`.
- `MAKEFLAGS += --no-builtin-rules` turns off make's implicit rules, so only
  the rules written in the Makefile apply.

Run each target in the container as `docker compose exec dev make <target>`,
or spawn the matching Zed task for supported targets (`build` for the default
target):

| Target         | Does                                                                                |
|----------------|-------------------------------------------------------------------------------------|
| (none)         | Build `build/kernel.elf`, the user programs, `build/mkfs`, `build/disk.img`, and `build/compile_commands.json` |
| `run`          | Build, then boot `build/kernel.elf` and `build/disk.img` in QEMU with Modern VirtIO-blk |
| `test`         | Build, create a fresh 2 MiB `build/test.img` with `build/mkfs`, and run the smoke test |
| `debug`        | Build, then boot halted at the first instruction waiting for LLDB on port 1234      |
| `lldb`         | Attach LLDB to the waiting QEMU instance (from a second terminal)                   |
| `format`       | Format C sources and headers (`kernel/`, `lib/`, `inc/`, `user/`, `tools/`) with `clang-format` |
| `format-check` | Check C sources and headers against `.clang-format` without modifying files         |
| `tidy`         | Run `clang-tidy` on all C sources (`kernel/`, `lib/`, `user/`, `tools/`) using `build/compile_commands.json` |
| `shellcheck`   | Run `shellcheck` on shell scripts (`test/*.sh`)                                     |
| `check`        | Run `format-check`, `shellcheck`, `make WERROR=1`, `make tidy WERROR=1`, and `test` |
| `clean`        | Delete `build/`                                                                     |

`make run` and `make debug` boot QEMU with `-smp 2` by default (override with
`SMP=<n>`, for example `make test SMP=4`) and attach `build/disk.img` using
`-global virtio-mmio.force-legacy=false` for Modern VirtIO MMIO v2. `make test`
recreates a separate `build/test.img` on every run so automated tests do not
dirty `build/disk.img`. Pass `OPT=<flags>` (for example `OPT=-O2`) to append
optimization flags to `CFLAGS` and `HOSTFLAGS`.

## Formatting and static analysis

C formatting and static checks are configured in `.clang-format` and
`.clang-tidy`:

- `make format` formats C sources and headers in `kernel/`, `lib/`, `inc/`,
  `user/`, and `tools/`. Assembly files (`.S`) are not covered.
- `make format-check` runs `clang-format --dry-run --Werror` over the same
  files to check formatting without modifying them.
- `make tidy` runs `clang-tidy` (`clang-analyzer-*` and `bugprone-*`, with
  `bugprone-easily-swappable-parameters`, `bugprone-reserved-identifier`, and
  `clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling`
  disabled) across `kernel/*.c`, `lib/*.c`, `user/*.c`, and `tools/*.c`.
  `.zed/settings.json` runs `clangd` inside the container, so the same
  diagnostics appear in Zed.
- `make shellcheck` runs `shellcheck` over `test/*.sh`.
- `make check` runs `format-check`, `shellcheck`, `make WERROR=1`,
  `make tidy WERROR=1`, and `make test` in sequence, matching CI.
- Passing `WERROR=1` adds `-Werror` to compiler/assembler flags (`make WERROR=1`)
  and `--warnings-as-errors='*'` to `clang-tidy` (`make tidy WERROR=1`). Keeping
  it optional leaves `-Werror` out of `build/compile_commands.json` during
  local editing while letting CI reject any warning.
- `.zed/settings.json` also runs `riscv-asm-lsp` (installed in the container at
  the version pinned in the `Dockerfile`) for `kernel/*.S`, through the Zed
  RISC-V Assembly extension. It takes each file's flags (`-march=rv64gc`,
  `-I inc`, ...) from `build/compile_commands.json`, so run `make` once before
  opening assembly files. Its built-in checks catch errors in unsaved text;
  `make` remains the reference.

## Smoke test (`test/smoke.sh`)

The smoke test boots the real kernel in QEMU and types into the shell:

1. Uses the fresh 2 MiB filesystem image `build/test.img` created by `build/mkfs`,
   creates a named pipe `build/test.in` for QEMU's standard input, and logs
   all output to `build/test.log`.
2. Waits for the `> ` prompt.
3. Types `pages`, `hello`, `pages`, `orphan` seven times, `regcheck`,
   `pipecheck`, `pages`, `hello | upper`, `pages`, `echo arg1 arg2 | upper`,
   `pages`, `memcheck`, `pages`, `blkcheck`, `pages`, `fscheck`, `pages`,
   `cat /persist`, `ls`, `pages`, `smpcheck`, `pages`, `count`, `pages`,
   `fault`, `pages`, `foo`, `pages`, `poweroff`, each ending in `\r` as a
   terminal would send it. `count` takes about a second, which gives the
   orphans' children time to finish and be freed before the next `pages`.
4. Waits for QEMU to exit.

It then checks the log and disk image:

| Check         | Passes when                                              |
|---------------|----------------------------------------------------------|
| `boot`        | The kernel banner appears                                |
| `smp_boot`    | Secondary hart 1 reports `Hart 0x0000000000000001 online` |
| `hello`       | `hello` printed its message                              |
| `count`       | `count` reached `count: 4`                               |
| `fault`       | The shell printed `exit: -1` for `fault`                 |
| `unknown`     | `foo` was reported as `Unknown command`                  |
| `regs`        | `regcheck` printed `regs: ok`: `gp` and `tp` are saved per program, and a new program starts with them cleared |
| `pipe`        | `pipecheck` printed `pipe: ok`: `close`, `dup`, and `pipe` pass all checks |
| `pipeline`    | `hello \| upper` printed `HELLO WORLD FROM U-MODE!`      |
| `args`        | `echo arg1 arg2 \| upper` printed `ARG1 ARG2`            |
| `mem`         | `memcheck` printed `mem: ok`: `sbrk`, demand paging, stack growth, and the guard page pass |
| `blk`         | `blkcheck` printed `blk: ok`: VirtIO-blk sector read/write round-trip and error checks pass |
| `fs`          | `fscheck` printed `fs: ok`: file R/W, `O_TRUNC`, multi-block I/O, directories, and `unlink` pass |
| `cat`         | `cat /persist` printed `ARBLEM-FS-OK`                    |
| `ls`          | `ls` listed `persist` in `/`                             |
| `smp`         | `smpcheck` printed `smp: ok`: parallel memory, FS, pipe, `tp`, and tick checks pass across harts |
| `blk_persist` | `ARBLEM-BLK-OK` persisted in `build/test.img` after QEMU exited |
| `fs_persist`  | `ARBLEM-FS-OK` persisted in `build/test.img` after QEMU exited |
| `orphan`      | `hello` ran 8 times: once alone, and once from each `orphan`, so orphans are freed and the thread table never fills up |
| `pages`       | All thirteen `pages` outputs are identical, so nothing leaked |
| `poweroff`    | QEMU exited with status 0                                |

The test fails at once if the log contains `panic: `, or if an expected line
does not appear within 20 seconds. On failure or interruption, a `trap` kills
QEMU and removes `build/test.in`, and the script prints the last 30 lines of
`build/test.log`.

## Continuous integration

[`.github/workflows/ci.yml`](../.github/workflows/ci.yml) runs on every `push`
to `main` and every `pull_request` targeting `main`:

1. Builds the development image from `Dockerfile` using Docker Buildx and the
   GitHub Actions layer cache (`type=gha`, `mode=max`), loading `arblem-dev`
   into the runner's Docker engine.
2. Runs `make format-check`, `make shellcheck`, `make WERROR=1`,
   `make tidy WERROR=1`, and `make test` inside `arblem-dev`, passing
   `--user "$(id -u):$(id -g)"` and mounting `$PWD` at the same path so `build/`
   stays writable across steps.
3. Uses `concurrency` to cancel outdated runs on the same pull request when new
   commits are pushed, while letting `main` pushes run to completion.
4. On failure, prints `build/test.log` (if present) to the job log and uploads
   it as the `smoke-test-log` artifact with a 7-day retention period.

## Debugging

### Reading a trap report

When a program faults, or the kernel hits a breakpoint, the kernel prints
`scause`, `sepc` and `stval`. To find the instruction at `sepc`, disassemble the
matching file inside the container:

```sh
docker compose exec dev llvm-objdump -d build/kernel.elf        # sepc >= 0x80200000
docker compose exec dev llvm-objdump -d build/user/fault.elf    # sepc around 0x40000000
```

Common `scause` values are listed in `kernel/riscv.h` (for example 13 = load
page fault, 15 = store page fault). For page faults, `stval` is the address
that was accessed.

### Breakpoints with LLDB

QEMU has a GDB server that LLDB can connect to. Start QEMU paused, waiting for
a debugger on port 1234 (Zed task: `debug`):

```sh
docker compose exec dev make debug
```

Then, in another terminal, attach LLDB (Zed task: `lldb`):

```sh
docker compose exec dev make lldb
```

Debug information (`-g`) is enabled by default in `CFLAGS` and `ASFLAGS`, so
LLDB can step through C source lines right away.

To quit QEMU, type `poweroff` in the shell, or press `Ctrl-A` and then `X`.
