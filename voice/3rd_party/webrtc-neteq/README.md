# WebRTC NetEq receive-delay components

This directory vendors the NetEq histogram, reorder optimizer, underrun
optimizer and tick timer from
[webrtc-sdk/webrtc at 45da21b2e48019b9b7c4ef158e73aad7cfb7793e](https://github.com/webrtc-sdk/webrtc/tree/45da21b2e48019b9b7c4ef158e73aad7cfb7793e),
the local `m150_release` checkout. The files retain their paths from the
WebRTC source tree.

The local changes replace `rtc_base/checks.h` and the `RTC_DCHECK` sites in
`histogram.cc` and `tick_timer.h` with standard `<cassert>`. The histogram
variable used by a debug check is marked `[[maybe_unused]]` for release builds.
This keeps the checks with the pinned Voice C++ compiler and removes the
dependency on WebRTC logging and Abseil. The algorithms and other source files
are unchanged.

The upstream BSD-style [LICENSE](LICENSE), [PATENTS](PATENTS), and
[AUTHORS](AUTHORS) accompany the sources.
