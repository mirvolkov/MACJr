# 20. Processes: a kernel, PIDs, spawn and kill

Until now the loader ran programs DOS style. The boot menu picked a
program, `exec_spawn()` gave it a task on CPU1, and the menu waited until it
ended. All the state of "the program" was a handful of globals in
`exec.c`: its descriptors, its keyboard queue, its ELF, its `jmp_buf` for
`sys_exit()`. There was room for exactly one. To grow towards a shell, a
program has to be able to start another one, so the loader became a
process table.

## Kernel and processes

The words are now fixed. The **kernel** is the firmware on CPU0:
`app_main`, the boot menu, and a new `kernel` task in `exec.c`. It is PID 0
and cannot be killed. A **process** is a task on CPU1 running an ELF (or a
program built into the firmware). Up to 4 processes can exist at once, all
at idle priority on CPU1, so every system task still comes first.

Each slot of the table holds what used to be global: PID, parent PID,
task, the loaded ELF, a copy of argv, the open descriptors, the tty
descriptor behind 0..2, the exit `jmp_buf`, the exit code and the kill
flags. A slot is free, loading, running, or ended. An ended process stays a
zombie, holding its exit code, until its parent reaps it.

## PIDs that show the tree

PIDs carry the family tree in their digits. The kernel's children are 1, 2,
3; the children of process P are `P*10 + 1`, `P*10 + 2` and so on:

```
0 kernel
└─1
  ├─11
  │ └─111
  └─12
```

Each parent hands out the lowest number it has free, 1 to 9, so a PID comes
back once its process is reaped. With 4 processes at most, PIDs never get
past four digits. The parent of any PID is just `pid / 10`, and "is A an
ancestor of B" is a loop that divides by ten.

## Spawn, wait, kill

The kernel side, in `exec.h`:

```
exec_spawn(tty, path, entry, argc, argv, &pid)
exec_wait(pid, &status)
exec_kill(pid)
```

Programs get the same calls through `macjr.h`: `sys_spawn`, `sys_wait`,
`sys_kill`, `sys_getpid`, `sys_getppid`. Errors come back as negative errno
values (`-ENOENT`, `-ENOEXEC`, `-EAGAIN` when 4 processes already run),
because programs cannot reach `errno`: picolibc keeps it per task, and the
loader cannot relocate that.

`spawn` loads the ELF in the caller's task, so a bad file fails at once and
not later inside the child, then starts the task and returns the PID. The
parent decides whether to block: the boot menu's `exec_launch()` is now
just `exec_spawn()` followed by `exec_wait()`. A child draws on its
parent's tty.

**FILO.** The newest running process is the active one: it gets the keys,
and the others wait inside `sys_getkey()`. All processes share one
keyboard queue. When a different process starts reading, the keys left
over from the last one are dropped, so a child's keys never turn up in its
parent.

## Killing, children first

`kill(pid)` marks the process and all its descendants, then waits until
they are gone. A marked process ends at its next blocking call (`read()`,
`select()`, the delays, `sys_getkey()`, `wait()`), which wait in 50 ms
slices and check in between. It then cleans up like any normal ending:

1. kill its own children and reap them,
2. close what it left open,
3. unload the ELF and become a zombie.

So a parent can never finish before its children. A process that never
blocks (a computing loop) is left to the kernel task. After a grace second
it suspends the task, deletes it and cleans up for it, youngest first,
never one that still has a living child. That step is still risky: a task
deleted while holding a firmware lock leaves the lock taken. For that
reason the kernel won't force a process that is in the middle of a spawn
and holding the process table's lock.

F + Cx, which killed "the program", now kills the active process. The
kernel task has its own keyboard reader for it. Cx alone remains "back" in
every app; making plain Cx a kill would have closed the MK-52 calculator
on every "clear X".

What programs take from the whole system goes back only when the **last**
process ends: USB, the SD card taken raw, PWM and ADC, and the monitor key.
That way a child ending can't stop its parent's USB drive.

## The monitor as top

The system monitor (F + K) lost its blank lines and became a dense page
like `top`. The summary takes six lines (cores, memory, temperature and
time, SD, Wi-Fi, MAC), then the process tree:

```
  PID S  CPU NAME
    0 R  12% kernel
    1 S   0% └─PROCTEST
   11 R  97%   └─PROCTEST
```

R is active, S is waiting for the keys, Z is a zombie. The CPU column is
each task's run time since the last refresh, as a share of one core; the
kernel row shows CPU0's load. The monitor cannot call `exec` (exec already
depends on the monitor), so `main.c` passes it a callback, the way the
Wi-Fi toggle is wired.

## Still open

- None of this has been tried on the board beyond boot. A test program,
  PROCTEST, spawned itself level by level and killed parents, trees and
  itself. It was written and flashed, then removed before it was ever run.
  Nested spawns, cascade kills and the forced delete are untested.
- No program uses `sys_spawn` yet. The first shell will be the real test.
- Signals: kill is the only one. A dispatcher and an app lifecycle are next
  on the roadmap.
