# Node-owned Props on inactive Filters

[PipeWireAO #16](https://github.com/DarrylGamroth/PipeWireAO/issues/16)
covers the native Filter behind both NDArray hosts. On `release/5.0.0` at
`4eff5081c14647ade40d5255a09a6cc05dcdcbec`, the existing implementation passed.
The changes add regression coverage and leave the production paths intact.

## Native contract

`test/test-filter-props.c` runs against a private daemon with separate owner
and observer connections from the same build. The observer binds the exported
Node only after a registry round trip. The owner connects inactive with no
ports and replaces all records in one `pw_filter_update_params` call. The
observer waits for the replacement events before enumerating again.

| Explicit records | Initial enum | Initial subscription | Replacement events | Final enum | Owner write / User callbacks |
| --- | --- | --- | --- | --- | --- |
| One | 10 | 10 | 20 | 20 | 1 / 1 |
| Three | 10, 11, 12 | 10, 11, 12 | 20, 21, 22 | 20, 21, 22 | 1 / 1 |

All records use `SPA_PARAM_Props` with distinct integer payloads. The write
uses 99 and must reach the owner before the User command is sent. Each case
has a five-second deadline and fails on errors from either core. With no
explicit records, a separate Filter with an audio converter exposed volume
and mute. Builds without that plugin still run both portless cases.

As a negative control, an isolated build routed Props and PropInfo directly
to `streams_enum_params` in `src/pipewire/filter.c`. Both portless cases
returned zero records at the first enumeration. The converter case passed.
Restoring the node-first lookup restored both portless cases. This was a
local simulation of the regression, with matching client and daemon builds.

## What the hosts can share

- Keep explicit record retention and enumeration in Filter. The existing
  `impl_enum_params` falls back to streams only on `-ENOENT`. A filtered
  or paginated query with zero matches still belongs to the node if it has
  explicit records.
- Both hosts use the Run and Reset status builders in `run-control.h` and
  publish a complete Props set. The shared remote test now validates gain,
  Run status and Reset status on subscription and fresh enumeration. It
  identifies each record by content, since the two hosts emit different orders.
- Keep snapshot acquisition and publication timing with each host.
  `ndarray-filter.c` borrows owner Props, can refresh gain while stopped,
  and can issue a second owner notification after Reset. The filter-chain
  module builds graph Props under its control lock and adopts gain changes
  on a process cycle. Its inactive test exercises Run and Reset, with gain
  unchanged. The generic portless test covers the User command separately
  from either host's Run and Reset protocol.

## Reproduction

```sh
meson setup build-props -Dauto_features=disabled -Dflatpak=disabled \
  -Dspa-plugins=enabled -Ddocs=disabled -Dexamples=disabled -Dtests=enabled
meson test -C build-props -j 4 --print-errorlogs --repeat 10 \
  test-filter-props pw-test-ndarray-filter-props pw-test-ndarray-filter-chain-props
```

All 30 runs passed. The focused Props and control checks also passed 7/7
in the working tree with the separate profiling edits. The broader suite
passed 42/42 with `-Dvideoconvert=enabled` and the
`spa/plugins/videoconvert/libspa-videoconvert.so` target built. Three
existing video stream tests failed at connect without that plugin, including
with the original test harness. These are functional tests with no
mixed-version, hardware or real-time claim.
