#!/usr/bin/env node
// Generates localized spoken warning WAV files (22050 Hz, 16-bit signed LE,
// mono PCM) for the OpenXR layer using the ElevenLabs Text-to-Speech API.
//
// Usage (PowerShell):
//   $env:ELEVENLABS_API_KEY = "sk_..."
//   $env:ELEVENLABS_VOICE_ID = "<voice-id>"
//   node scripts/generate-voice-warnings.mjs
//
// Optional flags:
//   --voice <id>      Override ELEVENLABS_VOICE_ID
//   --model <id>      Override ELEVENLABS_MODEL_ID (default: eleven_multilingual_v2)
//   --locale <code>   Generate a single locale (e.g. en, de, ja) instead of all 11
//   --dry-run         Print the planned requests and output paths without calling the API

import fs from 'node:fs'
import path from 'node:path'
import { fileURLToPath } from 'node:url'

const __dirname = path.dirname(fileURLToPath(import.meta.url))
const repoRoot = path.resolve(__dirname, '..')
const layerOutDir = path.join(repoRoot, 'layer', 'assets', 'sounds', 'warnings')
const appOutDir = path.join(repoRoot, 'app', 'src-tauri', 'resources', 'sounds', 'warnings')

const SAMPLE_RATE = 22050
const CHANNELS = 1
const BITS_PER_SAMPLE = 16

const WARNINGS = {
  'layer-conflict': {
    en: 'Warning. VectorXR has encountered potentially conflicting OpenXR layers. Please check the app for more details.',
    de: 'Warnung. VectorXR hat möglicherweise inkompatible OpenXR-Ebenen erkannt. Bitte prüfe die App für weitere Details.',
    'es-ES': 'Advertencia. VectorXR ha detectado capas de OpenXR que podrían entrar en conflicto. Consulta la aplicación para obtener más detalles.',
    fr: 'Avertissement. VectorXR a détecté des couches OpenXR potentiellement en conflit. Veuillez consulter l’application pour plus de détails.',
    ja: '警告。VectorXR が競合する可能性のある OpenXR レイヤーを検出しました。詳しくはアプリをご確認ください。',
    ko: '경고. VectorXR가 충돌할 수 있는 OpenXR 레이어를 감지했습니다. 자세한 내용은 앱을 확인해 주세요.',
    pl: 'Ostrzeżenie. VectorXR wykrył warstwy OpenXR, które mogą powodować konflikt. Sprawdź aplikację, aby uzyskać więcej szczegółów.',
    'pt-BR': 'Aviso. O VectorXR detectou camadas OpenXR potencialmente em conflito. Verifique o aplicativo para mais detalhes.',
    ru: 'Внимание. VectorXR обнаружил потенциально конфликтующие слои OpenXR. Пожалуйста, откройте приложение для подробностей.',
    'zh-CN': '警告。VectorXR 检测到可能存在冲突的 OpenXR 层。请查看应用以了解详情。',
    'zh-TW': '警告。VectorXR 偵測到可能發生衝突的 OpenXR 層。請查看應用程式以了解更多詳細資訊。',
  },
}

function wrapPcmAsWav(pcmBytes, sampleRate, channels, bitsPerSample) {
  const byteRate = sampleRate * channels * (bitsPerSample / 8)
  const blockAlign = channels * (bitsPerSample / 8)
  const header = Buffer.alloc(44)
  header.write('RIFF', 0, 'ascii')
  header.writeUInt32LE(36 + pcmBytes.length, 4)
  header.write('WAVE', 8, 'ascii')
  header.write('fmt ', 12, 'ascii')
  header.writeUInt32LE(16, 16) // PCM fmt chunk size
  header.writeUInt16LE(1, 20) // audio format = 1 (PCM)
  header.writeUInt16LE(channels, 22)
  header.writeUInt32LE(sampleRate, 24)
  header.writeUInt32LE(byteRate, 28)
  header.writeUInt16LE(blockAlign, 32)
  header.writeUInt16LE(bitsPerSample, 34)
  header.write('data', 36, 'ascii')
  header.writeUInt32LE(pcmBytes.length, 40)
  return Buffer.concat([header, pcmBytes])
}

function parseArgs(argv) {
  const opts = {
    voice: process.env.ELEVENLABS_VOICE_ID || '',
    model: process.env.ELEVENLABS_MODEL_ID || 'eleven_multilingual_v2',
    locale: 'all',
    dryRun: false,
  }
  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i]
    if (arg === '--voice' && argv[i + 1]) opts.voice = argv[++i]
    else if (arg === '--model' && argv[i + 1]) opts.model = argv[++i]
    else if (arg === '--locale' && argv[i + 1]) opts.locale = argv[++i]
    else if (arg === '--dry-run') opts.dryRun = true
    else {
      console.error(`Unknown argument: ${arg}`)
      process.exit(2)
    }
  }
  return opts
}

async function synthesize(apiKey, voiceId, modelId, text) {
  const url = `https://api.elevenlabs.io/v1/text-to-speech/${encodeURIComponent(voiceId)}?output_format=pcm_22050`
  const response = await fetch(url, {
    method: 'POST',
    headers: {
      'xi-api-key': apiKey,
      'Content-Type': 'application/json',
      Accept: 'application/octet-stream',
    },
    body: JSON.stringify({
      text,
      model_id: modelId,
      voice_settings: {
        stability: 0.6,
        similarity_boost: 0.75,
        style: 0.0,
        use_speaker_boost: true,
      },
    }),
  })
  if (!response.ok) {
    const body = await response.text().catch(() => '')
    throw new Error(`ElevenLabs HTTP ${response.status}: ${body.slice(0, 300)}`)
  }
  return Buffer.from(await response.arrayBuffer())
}

async function main() {
  const opts = parseArgs(process.argv.slice(2))
  const apiKey = process.env.ELEVENLABS_API_KEY || ''

  if (!opts.dryRun) {
    if (!apiKey) {
      console.error('ELEVENLABS_API_KEY is not set.')
      process.exit(2)
    }
    if (!opts.voice) {
      console.error('ELEVENLABS_VOICE_ID is not set (or pass --voice <id>).')
      process.exit(2)
    }
    fs.mkdirSync(layerOutDir, { recursive: true })
    fs.mkdirSync(appOutDir, { recursive: true })
  }

  for (const [stem, entries] of Object.entries(WARNINGS)) {
    const locales = opts.locale === 'all' ? Object.keys(entries) : [opts.locale]
    for (const locale of locales) {
      const text = entries[locale]
      if (!text) {
        console.error(`Unsupported locale '${locale}'. Supported: ${Object.keys(entries).join(', ')}`)
        process.exit(2)
      }
      const fileName = `${stem}-${locale}.wav`
      const layerDest = path.join(layerOutDir, fileName)
      const appDest = path.join(appOutDir, fileName)
      if (opts.dryRun) {
        console.log(`[dry-run] ${fileName} (${opts.model}): ${text}`)
        continue
      }
      process.stdout.write(`Generating ${fileName}... `)
      const pcm = await synthesize(apiKey, opts.voice, opts.model, text)
      const wav = wrapPcmAsWav(pcm, SAMPLE_RATE, CHANNELS, BITS_PER_SAMPLE)
      fs.writeFileSync(layerDest, wav)
      fs.writeFileSync(appDest, wav)
      const seconds = (pcm.length / (SAMPLE_RATE * CHANNELS * (BITS_PER_SAMPLE / 8))).toFixed(2)
      console.log(`ok (${(wav.length / 1024).toFixed(1)} KiB, ${seconds} s)`)
    }
  }
}

main().catch((err) => {
  console.error(err.message || err)
  process.exit(1)
})
