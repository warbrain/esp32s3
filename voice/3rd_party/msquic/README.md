# MsQuic for Voice

This snapshot contains the Windows user-mode library sources from MsQuic v2.6.5
and its pinned XDP public headers. See [UPSTREAM_REVISION](UPSTREAM_REVISION)
for the source commits. The build uses Windows Schannel and the Windows SDK.

The Voice CMake integration scopes the MSVC analyzer's C28020 suppression to
`crypto_tls.c`, where the flagged input is a two-bit value.

From the repository root, run `./tools/build-agent.ps1 -Target Voice` in
PowerShell. This builds MsQuic and stages the resulting DLL beside `voice.exe`.
With Visual Studio, the Release executable and its DLL are in
`voice/build/bin/Release`. To refresh just the deployed DLL, use
`cmake --build voice/build --config Release --target voice_msquic_runtime`.
The intermediate DLL and linker PDB are in `voice/build/msquic/bin/Release`.

Use a separate build directory for comparisons. The source baseline uses the
upstream Release optimizations and leaves PGO training and MsQuic logging off
by default. It omits the prebuilt upstream PGO profiles. For an ETW diagnostic
build, configure with `-DQUIC_ENABLE_LOGGING=ON -DQUIC_LOGGING_TYPE=etw` and
retain the matching PDB.

The standalone probe also builds from this source tree. From the x64 developer
prompt, build and run its loopback test with:

```powershell
cmake -S voice/tools/quic_probe -B voice/build/quic-source-check -G "Visual Studio 18 2026" -A x64
cmake --build voice/build/quic-source-check --config Release
ctest --test-dir voice/build/quic-source-check -C Release --output-on-failure
```
