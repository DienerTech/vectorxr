import { invoke } from '@tauri-apps/api/core'
import { layerLanguage, t } from '../i18n/index.ts'
import {
  defaultConfig,
  normalizeConfig,
  savedOsdRowOrder,
  type ConfigEnvelope,
  type RuntimePacingObservation,
  type TurboMetricsSession,
  type VectorXRConfig,
} from './model'
import type { GpuCapabilities } from './motionSource'

const localKey = 'vectorxr-config'

interface SaveFilePickerHandle {
  createWritable(): Promise<{
    write(data: BlobPart): Promise<void>
    close(): Promise<void>
  }>
}

type SaveFilePickerWindow = Window & {
  showSaveFilePicker?: (options: {
    suggestedName?: string
    types?: Array<{
      description: string
      accept: Record<string, string[]>
    }>
  }) => Promise<SaveFilePickerHandle>
}

export interface LogFileEntry {
  name: string
  path: string
  modifiedUnixSeconds: number
  content: string
}

export interface LogSnapshot {
  directory: string
  activePath: string
  files: LogFileEntry[]
}

export interface SeenApplication {
  exe: string
  firstSeenUnixSeconds: number
  lastSeenUnixSeconds: number
  launchCount: number
}

export interface SeenAppsEnvelope {
  path: string
  observations: SeenApplication[]
}

export interface ActiveRuntimeInfo {
  manifestPath: string
  name: string | null
}

export interface RuntimePacingEnvelope {
  path: string
  observations: RuntimePacingObservation[]
  activeRuntime: ActiveRuntimeInfo | null
}

export interface ResetStoredDataEnvelope {
  configPath: string
  seenAppsPath: string
  config: VectorXRConfig
}

export interface InputDeviceInfo {
  deviceGuid: string
  productGuid: string
  deviceName: string
  productName: string
  buttonCount: number
  hatCount: number
}

export interface CapturedDeviceBinding {
  deviceGuid: string
  productGuid: string
  deviceName: string
  inputPath: string
  inputLabel: string
  inputIndex: number
}

export type OpenXrLayerRegistrySliceId = 'hklm64' | 'hkcu64' | 'hklm32'
export type OpenXrLayerSignatureStatus = 'signed' | 'unsigned' | 'invalid' | 'unknown'
export type OpenXrLayerMoveDirection = 'up' | 'down'

export interface OpenXrLayerEntry {
  slice: OpenXrLayerRegistrySliceId
  manifestPath: string
  layerName: string
  description: string
  libraryPath?: string
  enabled: boolean
  order: number
  signatureStatus: OpenXrLayerSignatureStatus
  signatureStatusDescription: string
  signatureSignerSubject?: string
  signatureSignerIssuer?: string
  signatureSignerThumbprint?: string
  signatureSignerNotBefore?: string
  signatureSignerNotAfter?: string
  isVectorXr: boolean
  manifestExists: boolean
  libraryExists: boolean
  error?: string
}

export interface OpenXrLayerRegistrySlice {
  id: OpenXrLayerRegistrySliceId
  label: string
  registryPath: string
  recommended: boolean
  uncommon: boolean
  requiresElevationForWrites: boolean
  layers: OpenXrLayerEntry[]
}

export interface OpenXrLayerSnapshot {
  processElevated: boolean
  slices: OpenXrLayerRegistrySlice[]
}

function tauriAvailable(): boolean {
  return typeof window !== 'undefined' && '__TAURI_INTERNALS__' in window
}

function localEnvelope(): ConfigEnvelope {
  const stored = window.localStorage.getItem(localKey)
  if (!stored) {
    return {
      path: './config/vectorxr.settings.json',
      config: defaultConfig(),
    }
  }

  return {
    path: './config/vectorxr.settings.json',
    config: normalizeConfig(JSON.parse(stored) as unknown),
  }
}

export async function loadConfigEnvelope(): Promise<ConfigEnvelope> {
  if (!tauriAvailable()) {
    return localEnvelope()
  }

  const envelope = await invoke<ConfigEnvelope>('load_config')
  return {
    ...envelope,
    config: normalizeConfig(envelope.config),
  }
}

export async function saveConfigEnvelope(config: VectorXRConfig): Promise<string> {
  // The layer draws the OSD in the app's language unless core.osd.language
  // names one; it reads the app's from appLanguage.
  config = { ...config, core: { ...config.core, osd: { ...config.core.osd, appLanguage: layerLanguage() } as VectorXRConfig['core']['osd'] } }
  if (!tauriAvailable()) {
    window.localStorage.setItem(localKey, JSON.stringify(config))
    return './config/vectorxr.settings.json'
  }

  return invoke<string>('save_config', { config })
}

export async function resetStoredData(): Promise<ResetStoredDataEnvelope> {
  if (!tauriAvailable()) {
    const config = defaultConfig()
    window.localStorage.setItem(localKey, JSON.stringify(config))
    return {
      configPath: './config/vectorxr.settings.json',
      seenAppsPath: './config/seen-apps.json',
      config,
    }
  }

  const envelope = await invoke<ResetStoredDataEnvelope>('reset_stored_data')
  return {
    ...envelope,
    config: normalizeConfig(envelope.config),
  }
}

export async function exportConfigFile(config: VectorXRConfig): Promise<boolean> {
  const normalized = normalizeConfig(config)
  const osd = savedOsdRowOrder(normalized.core.osd)
  osd.customPresets = osd.customPresets.map(preset => ({ ...preset, settings: savedOsdRowOrder(preset.settings) }))
  const content = JSON.stringify({ ...normalized, core: { ...normalized.core, osd } }, null, 2)
  const pickerWindow = window as SaveFilePickerWindow

  if (pickerWindow.showSaveFilePicker) {
    try {
      const handle = await pickerWindow.showSaveFilePicker({
        suggestedName: 'settings.json',
        types: [
          {
            description: t('settings.fileTypes.jsonConfig'),
            accept: { 'application/json': ['.json'] },
          },
        ],
      })
      const writable = await handle.createWritable()
      await writable.write(content)
      await writable.close()
      return true
    } catch (error) {
      if (error instanceof DOMException && error.name === 'AbortError') {
        return false
      }
      throw error
    }
  }

  const blob = new Blob([content], { type: 'application/json' })
  const url = URL.createObjectURL(blob)
  const link = document.createElement('a')
  link.href = url
  link.download = 'settings.json'
  document.body.appendChild(link)
  link.click()
  link.remove()
  window.setTimeout(() => URL.revokeObjectURL(url), 0)
  return true
}

// Every graphics card, and whether any has NVIDIA's optical flow hardware
// (checked once per app run).
export async function loadGpuCapabilities(): Promise<GpuCapabilities> {
  if (!tauriAvailable()) {
    return { probed: false, adapters: [], opticalFlow: false, error: 'not running in the VectorXR app' } // i18n-ignore: stands in for the backend's error text
  }

  return invoke<GpuCapabilities>('load_gpu_capabilities')
}

export async function listInputDevices(): Promise<InputDeviceInfo[]> {
  if (!tauriAvailable()) {
    return []
  }

  return invoke<InputDeviceInfo[]>('list_input_devices')
}

export async function captureDeviceBinding(deviceGuid: string, timeoutMs = 15_000): Promise<CapturedDeviceBinding | null> {
  if (!tauriAvailable()) {
    return null
  }

  return invoke<CapturedDeviceBinding | null>('capture_device_binding', { deviceGuid, timeoutMs })
}

export async function cancelDeviceBindingCapture(): Promise<void> {
  if (!tauriAvailable()) {
    return
  }

  await invoke('cancel_device_binding_capture')
}

export async function pickSoundFile(): Promise<string | null> {
  if (!tauriAvailable()) {
    return null
  }

  const { open } = await import('@tauri-apps/plugin-dialog')
  const selected = await open({
    multiple: false,
    directory: false,
    filters: [{ name: t('settings.fileTypes.wavAudio'), extensions: ['wav'] }],
  })

  return typeof selected === 'string' ? selected : null
}

// A folder chosen in the system's folder picker; null when it is canceled.
export async function pickFolder(startIn?: string): Promise<string | null> {
  if (!tauriAvailable()) {
    return null
  }

  const { open } = await import('@tauri-apps/plugin-dialog')
  const selected = await open({ multiple: false, directory: true, defaultPath: startIn || undefined })

  return typeof selected === 'string' ? selected : null
}

// One of the PC's monitors. `name` is its device name as the system reports
// it (\\.\DISPLAY2), which is what the stabilized mirror window's settings save.
export interface MonitorInfo {
  name: string
  width: number
  height: number
  primary: boolean
}

// The PC's monitors, for the stabilized mirror window's Fill a monitor
// picker. Empty outside the desktop app.
export async function listMonitors(): Promise<MonitorInfo[]> {
  if (!tauriAvailable()) {
    return []
  }

  const { availableMonitors, primaryMonitor } = await import('@tauri-apps/api/window')
  const [monitors, primary] = await Promise.all([availableMonitors(), primaryMonitor().catch(() => null)])
  const seen = new Set<string>()
  return monitors.flatMap((monitor) => {
    const name = monitor.name ?? ''
    if (!name || seen.has(name)) return []
    seen.add(name)
    return [{ name, width: monitor.size.width, height: monitor.size.height, primary: primary?.name === name }]
  })
}

// A PNG chosen in the system's file picker, for Performance Crop's fill; null
// when it is canceled.
export async function pickCropFillImage(startIn?: string): Promise<string | null> {
  if (!tauriAvailable()) {
    return null
  }

  const { open } = await import('@tauri-apps/plugin-dialog')
  const selected = await open({
    multiple: false,
    directory: false,
    defaultPath: startIn || undefined,
    filters: [{ name: t('settings.fileTypes.pngImage'), extensions: ['png'] }],
  })

  return typeof selected === 'string' ? selected : null
}

// Where screenshots go when no folder is chosen: VectorXR in the Windows
// Pictures folder. Empty outside the desktop app.
export async function defaultScreenshotFolder(): Promise<string> {
  if (!tauriAvailable()) {
    return ''
  }

  return invoke<string>('default_screenshot_folder')
}

// Opens the screenshot folder (`folder`, or the default one). The default
// folder is created first; a custom folder that does not exist yet is an
// error, since it may not be saved.
export async function openScreenshotFolder(folder?: string): Promise<void> {
  if (!tauriAvailable()) {
    return
  }

  await invoke('open_screenshot_folder', { folder: folder?.trim() || null })
}

export async function playTestSound(path: string, activate: boolean, volume = 100, defaultName?: string): Promise<void> {
  if (!tauriAvailable()) {
    return
  }

  await invoke('play_test_sound', { path: path.trim() ? path : null, activate, volume, defaultName: defaultName ?? null })
}

export async function loadLogSnapshot(): Promise<LogSnapshot> {
  if (!tauriAvailable()) {
    return {
      directory: './logs',
      activePath: '',
      files: [],
    }
  }

  return invoke<LogSnapshot>('load_log_snapshot')
}

export async function openFileDirectory(path: string): Promise<void> {
  if (!tauriAvailable() || !path) {
    return
  }

  await invoke('open_file_directory', { path })
}

// The local community-config override (%LOCALAPPDATA%\VectorXR\config\community.override.json),
// or null. Outside the app (a browser preview), the same JSON is read from
// localStorage under vectorxr-community-override.
export async function loadCommunityOverride(): Promise<string | null> {
  if (!tauriAvailable()) {
    try {
      return window.localStorage.getItem('vectorxr-community-override')
    } catch {
      return null
    }
  }

  return invoke<string | null>('load_community_override')
}

export async function openExternalUrl(url: string): Promise<void> {
  if (!url) {
    return
  }

  if (!tauriAvailable()) {
    window.open(url, '_blank', 'noopener,noreferrer')
    return
  }

  await invoke('open_external_url', { url })
}

export async function loadSeenApps(): Promise<SeenAppsEnvelope> {
  if (!tauriAvailable()) {
    return {
      path: './config/seen-apps.json',
      observations: [],
    }
  }

  return invoke<SeenAppsEnvelope>('load_seen_apps')
}

export async function clearSeenApps(): Promise<string> {
  if (!tauriAvailable()) {
    return './config/seen-apps.json'
  }

  return invoke<string>('clear_seen_apps')
}

export async function loadRuntimePacing(): Promise<RuntimePacingEnvelope> {
  if (!tauriAvailable()) {
    return {
      path: './config/runtime-pacing.json',
      observations: [],
      activeRuntime: null,
    }
  }

  return invoke<RuntimePacingEnvelope>('load_runtime_pacing')
}

export async function clearRuntimePacingObservation(runtimeName: string): Promise<RuntimePacingEnvelope> {
  if (!tauriAvailable()) {
    return {
      path: './config/runtime-pacing.json',
      observations: [],
      activeRuntime: null,
    }
  }

  return invoke<RuntimePacingEnvelope>('clear_runtime_pacing_observation', { runtimeName })
}

export interface TurboMetricsEnvelope {
  path: string
  sessions: TurboMetricsSession[]
}

export async function loadTurboMetrics(): Promise<TurboMetricsEnvelope> {
  if (!tauriAvailable()) {
    return {
      path: './config/turbo-metrics.json',
      sessions: [],
    }
  }

  return invoke<TurboMetricsEnvelope>('load_turbo_metrics')
}

export async function clearTurboMetrics(): Promise<TurboMetricsEnvelope> {
  if (!tauriAvailable()) {
    return {
      path: './config/turbo-metrics.json',
      sessions: [],
    }
  }

  return invoke<TurboMetricsEnvelope>('clear_turbo_metrics')
}

export interface QuadViewDimensions {
  width: number
  height: number
  allocatedWidth: number
  allocatedHeight: number
}

export interface TurboRecoveryRecord {
  runtimeVersion?: string
  systemName?: string
  graphicsApi?: string
  processId?: number
  processCreated?: string
  application: string
  runtime: string
  mode: string
  reason: string
  state: string
  fingerprint: string
  updatedAtUnixMilliseconds: number
}

export interface RuntimeStatusSession {
  quadviewsDimensions?: QuadViewDimensions[]
  quadviewsDimensionsAt?: number
  protocolVersion: number
  sessionId: string
  processId: number
  application: string
  updatedAtUnixMilliseconds: number
  acknowledgedRevision: number
  capabilities: { quadviewsDiagnosticVisualization: boolean; osd?: boolean }
  // turboState may be 'framegen' when Turbo yields to Frame Generation.
  // framegenState: 'off' | 'waiting' | 'active' | 'standby' | 'paused' | 'unavailable';
  // framegenDepth: 'in-use' | 'checking' | 'not-sent' | 'not-readable' | 'empty' | 'unusable', or empty
  // before generated frames; Frame Generation fields are absent with older layers.
  // mirrorState (the stabilized mirror window): 'off' | 'pending' | 'active' | 'hidden' |
  //   'unsupported' | 'failed', or empty from older layers; mirrorReason is the layer's
  //   English text, shown as it reads.
  state: { osdVisible?: boolean; osdCompact?: boolean; osdMessage?: string; quadviewsDiagnosticVisualization: boolean; turboState?: string; turboReason?: string; framegenState?: string; framegenReason?: string; framegenDepth?: string; framegenFlow?: string; framegenFlowMode?: string; framegenFlowReason?: string; cropState?: string; cropReason?: string; imageState?: string; imageReason?: string; imageSharpening?: string; mirrorVisible?: boolean; mirrorState?: string; mirrorReason?: string }
}

export interface RuntimeStatusEnvelope {
  faults: TurboRecoveryRecord[]
  recovery: TurboRecoveryRecord[]
  sessions: RuntimeStatusSession[]
}

export async function loadRuntimeStatus(): Promise<RuntimeStatusEnvelope> {
  if (!tauriAvailable()) {
    return { sessions: [], recovery: [], faults: [] }
  }
  const status = await invoke<RuntimeStatusEnvelope>('load_runtime_status')
  return { ...status, faults: status.faults ?? [] }
}

export async function clearTurboSafetyBlock(fingerprint: string): Promise<void> {
  if (tauriAvailable()) await invoke('clear_turbo_safety_block', { fingerprint })
}

export async function clearTurboFaultLogs(): Promise<void> {
  if (tauriAvailable()) await invoke('clear_turbo_fault_logs')
}

export interface DebugSourceSnapshot {
  files: { archivePath: string; sourcePath: string; content: string | null; originalBytes: number; truncated: boolean; error: string | null }[]
  warnings: string[]
}

export async function loadDebugSources(): Promise<DebugSourceSnapshot> {
  if (!tauriAvailable()) return { files: [], warnings: ['Raw diagnostic files are available only in the desktop app.'] } // i18n-ignore: debug package content
  return invoke<DebugSourceSnapshot>('load_debug_sources')
}

export function setRuntimeMirrorVisible(sessionId: string, visible: boolean): Promise<number> {
  return invoke<number>('set_runtime_mirror_visible', { sessionId, visible })
}

export async function setRuntimeQuadViewsDiagnosticVisualization(
  sessionId: string,
  enabled: boolean,
): Promise<number> {
  if (!tauriAvailable()) {
    return 0
  }
  return invoke<number>('set_runtime_quadviews_diagnostic_visualization', {
    sessionId,
    enabled,
  })
}

// Rescan inputs: running games look again for bound devices that were not
// connected. Resolves to how many games are running with VectorXR.
export async function requestInputRescan(): Promise<number> {
  if (!tauriAvailable()) {
    return 0
  }
  return invoke<number>('request_input_rescan')
}

export async function loadOpenXrLayers(includeSignatures = false): Promise<OpenXrLayerSnapshot> {
  if (!tauriAvailable()) {
    return {
      processElevated: false,
      slices: [
        {
          id: 'hklm64',
          label: t('layers.slices.hklm64'),
          registryPath: String.raw`HKLM\Software\Khronos\OpenXR\1\ApiLayers\Implicit`,
          recommended: true,
          uncommon: false,
          requiresElevationForWrites: true,
          layers: [],
        },
      ],
    }
  }

  return invoke<OpenXrLayerSnapshot>('load_openxr_layers', { includeSignatures })
}

export async function ensureOpenXrLayerElevation(): Promise<void> {
  if (!tauriAvailable()) {
    return
  }

  await invoke('ensure_openxr_layer_elevation')
}

export async function setOpenXrLayerEnabled(
  slice: OpenXrLayerRegistrySliceId,
  manifestPath: string,
  enabled: boolean,
): Promise<OpenXrLayerSnapshot> {
  return invoke<OpenXrLayerSnapshot>('set_openxr_layer_enabled', { slice, manifestPath, enabled })
}

export async function moveOpenXrLayer(
  slice: OpenXrLayerRegistrySliceId,
  manifestPath: string,
  direction: OpenXrLayerMoveDirection,
): Promise<OpenXrLayerSnapshot> {
  return invoke<OpenXrLayerSnapshot>('move_openxr_layer', { slice, manifestPath, direction })
}

export async function deleteOpenXrLayer(
  slice: OpenXrLayerRegistrySliceId,
  manifestPath: string,
): Promise<OpenXrLayerSnapshot> {
  return invoke<OpenXrLayerSnapshot>('delete_openxr_layer', { slice, manifestPath })
}
