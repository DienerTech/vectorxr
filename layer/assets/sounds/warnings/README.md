# Localized voice warning clips

Place 16-bit signed PCM WAV files (recommended: 22050 Hz mono, <= 15 s) here to
enable spoken startup warnings when VectorXR detects a potentially conflicting
OpenXR API layer at `xrBeginSession`:

- `layer-conflict-en.wav` (fallback when the active language's clip is missing)
- `layer-conflict-de.wav`
- `layer-conflict-es-ES.wav`
- `layer-conflict-fr.wav`
- `layer-conflict-ja.wav`
- `layer-conflict-ko.wav`
- `layer-conflict-pl.wav`
- `layer-conflict-pt-BR.wav`
- `layer-conflict-ru.wav`
- `layer-conflict-zh-CN.wav`
- `layer-conflict-zh-TW.wav`

To generate all 11 clips with ElevenLabs:

```powershell
$env:ELEVENLABS_API_KEY = "sk_..."
$env:ELEVENLABS_VOICE_ID = "<your-voice-id>"
node scripts/generate-voice-warnings.mjs
```

If a clip is absent, the layer skips playback silently and still shows the
conflict warning in the log, OSD, and desktop app.

Once the WAV files are generated and you want to ship them in the Tauri
installer, add the `resources/vectorxr-layer/sounds/warnings/layer-conflict-*.wav`
entries (and optionally `resources/sounds/warnings/...`) to
`app/src-tauri/tauri.conf.json` under `bundle.resources`. `scripts/Stage-ReleasePayload.ps1`
copies any present `sounds/warnings/*.wav` automatically, and `layer/CMakeLists.txt`
copies them beside the local built DLL.
