# Clearing object parameters on SDK 5

[PipeWireAO #19](https://github.com/DarrylGamroth/PipeWireAO/issues/19)
was verified on Linux x86-64 with glibc 2.41, starting at
`30c27539ead36b15ea958167c898276217819ae5` on `release/5.0.0`.
The separate `pwao-19` worktree on `codex/pwao-19-parameter-clear`
excluded ongoing profiling edits.

A zero-length resize of a populated list freed its storage and returned
NULL. The allocation failure path freed the same list again. The shared
[parameter merger](../../src/pipewire/introspect.c) now resizes only
nonempty lists. An explicit clear frees the list once, clears the pointer
and resets the count. A missing PARAMS bit preserves the list.

## Native checks

The [regression tests](../../test/test-introspect.c) exercise Node, Port
and Device through both cumulative merge and reset/update. They check
identical and changed flags, user counters, a properties-only update,
two consecutive clears, repopulation and teardown. All six cases aborted
with SIGABRT on the original implementation. All six passed after the fix,
including with glibc allocator checking. Both standalone C programs from
the issue exited 0 against the patched install. The full suite passed
131/131 with sanitizers disabled.

```sh
work=$(mktemp -d)
meson setup "$work/build" --prefix="$work/sdk" --libdir=lib \
  -Dauto_features=disabled -Dflatpak=disabled -Dspa-plugins=enabled \
  -Dvideoconvert=enabled -Ddocs=disabled -Dexamples=disabled \
  -Dtests=enabled -Dsession-managers=[]
ninja -C "$work/build" -j8 install
"$work/build/test/test-pw-utils" --filter-suite=introspect
LD_PRELOAD=libc_malloc_debug.so.0 GLIBC_TUNABLES=glibc.malloc.check=3 \
  "$work/build/test/test-pw-utils" --filter-suite=introspect
meson test -C "$work/build" -j4 --print-errorlogs
```

## Managed tracker checks

Julia 1.13.5 used a clean archive of
[PipeWireAO.jl at 9120346](https://github.com/DarrylGamroth/PipeWireAO.jl/blob/9120346317174d2cf40f01ed3b943c82ed45cd7d/test/current_info.jl).
A temporary Julia depot mapped the PipeWireAO_jll 5.0.0+0 artifact to
the patched install. The check compared the resolved library path from
`Libdl.dlpath` with the installed library before calling the fixtures.

All 156 existing tracker assertions passed. A local fixture using
`invoke_tracker_info` passed 10 further assertions for each object type.
It sent PARAMS with `ParamInfo(3, 1, 1, 0)`, PROPERTIES with an empty
parameter vector, two masked empty lists, then PARAMS with
`ParamInfo(4, 7, 1, 0)`. It checked retained and cleared values, cumulative
masks, callback status and both saved snapshots after close. Clients
using the published 5.0.0+0 binary need a rebuilt SDK to receive the fix.
