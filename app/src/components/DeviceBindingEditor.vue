<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'

import { cancelDeviceBindingCapture, captureDeviceBinding, type InputDeviceInfo } from '../lib/commands'
import { errorText } from '../lib/errors'
import {
  inputDeviceDiscovery,
  pauseInputDeviceDiscovery,
  refreshInputDevices,
  resumeInputDeviceDiscovery,
  startInputDeviceDiscovery,
  stopInputDeviceDiscovery,
} from '../lib/inputDeviceDiscovery'
import { isDeclaredModifier, modifierLabel, preserveBindingSound, withBindingModifier, type DeviceBinding, type InputModifier } from '../lib/model'
import { useConfigStore } from '../stores/configStore'
import { t, type MessageKey } from '../i18n/index.ts'

const props = defineProps<{
  modelValue: DeviceBinding
  // Edits a declared modifier itself (Settings > Core) rather than a binding.
  modifierEditor?: boolean
}>()

// Pressing a declared modifier while listening, as one presses Shift then B,
// makes the binding require it and keeps listening for the button.
const store = useConfigStore()
const declaredModifiers = computed<InputModifier[]>(() => store.state.config.core.modifiers ?? [])

const emit = defineEmits<{
  'update:modelValue': [value: DeviceBinding]
}>()

const {
  devices,
  loading,
  hasCompletedInitialScan,
  lastRefreshFailed,
  lastRefreshError,
} = inputDeviceDiscovery
const capturing = ref(false)
const canCancelCapture = ref(false)
const cancelRequested = ref(false)
const captureSecondsRemaining = ref(0)
const status = ref('')
const metadataOpen = ref(false)
const manualInputOpen = ref(false)

const CAPTURE_TIMEOUT_MS = 15_000
const CAPTURE_CANCEL_DEBOUNCE_MS = 1_000


let captureCountdownIntervalId: ReturnType<typeof window.setInterval> | null = null
let captureCancelDelayId: ReturnType<typeof window.setTimeout> | null = null
let captureDeadline = 0

const selectedDevice = computed(() => devices.value.find((device) => device.deviceGuid === props.modelValue.deviceGuid) ?? null)
const hatDirections = {
  up: 'bindings.device.hatDirections.up',
  'up-right': 'bindings.device.hatDirections.upRight',
  right: 'bindings.device.hatDirections.right',
  'down-right': 'bindings.device.hatDirections.downRight',
  down: 'bindings.device.hatDirections.down',
  'down-left': 'bindings.device.hatDirections.downLeft',
  left: 'bindings.device.hatDirections.left',
  'up-left': 'bindings.device.hatDirections.upLeft',
} as const satisfies Record<string, MessageKey>
type HatDirection = keyof typeof hatDirections
const manualInputOptions = computed(() => {
  const device = selectedDevice.value
  if (!device) return []

  const options = Array.from({ length: device.buttonCount }, (_, index) => ({
    path: `button-${index + 1}`,
    label: t('bindings.device.button', { number: index + 1 }),
  }))
  for (let hatIndex = 1; hatIndex <= device.hatCount; hatIndex += 1) {
    for (const [path, directionKey] of Object.entries(hatDirections)) {
      options.push({ path: `hat-${hatIndex}-${path}`, label: t('bindings.device.hatInput', { number: hatIndex, direction: t(directionKey) }) })
    }
  }
  return options
})
const hasBoundDevice = computed(() => props.modelValue.deviceGuid.trim().length > 0)
const isBoundDeviceDisconnected = computed(() => (
  hasCompletedInitialScan.value &&
  !lastRefreshFailed.value &&
  hasBoundDevice.value &&
  !selectedDevice.value
))
const disconnectedDeviceName = computed(() => props.modelValue.deviceName?.trim() || t('bindings.device.disconnectedName'))
const deviceName = computed(() => {
  if (selectedDevice.value) {
    return selectedDevice.value.deviceName
  }

  if (isBoundDeviceDisconnected.value) {
    return disconnectedDeviceName.value
  }

  return props.modelValue.deviceGuid || t('bindings.device.noDeviceSelected')
})
// The saved inputLabel stays in English (the backend's and the layer's
// wording); a button or HAT path is shown in the app's language instead.
const inputLabel = computed(() => translatedInputLabel(props.modelValue.inputPath) || props.modelValue.inputLabel?.trim() || labelForInputPath(props.modelValue.inputPath))
const captureButtonLabel = computed(() => {
  if (!capturing.value) return t('bindings.device.capture')
  if (cancelRequested.value) return t('bindings.device.canceling')
  if (!canCancelCapture.value) return t('bindings.device.listening', { seconds: captureSecondsRemaining.value })
  return t('bindings.device.cancelListening', { seconds: captureSecondsRemaining.value })
})

onMounted(() => {
  void startInputDeviceDiscovery().then(() => updateRefreshStatus())
  window.addEventListener('keydown', onKeydown, true)
})

onBeforeUnmount(() => {
  window.removeEventListener('keydown', onKeydown, true)
  stopInputDeviceDiscovery()
  stopCaptureUi()
  if (capturing.value) {
    void cancelDeviceBindingCapture()
  }
})

// A button or HAT path in the app's language, '' for any other path.
function translatedInputLabel(inputPath: string) {
  const normalized = inputPath.trim()
  const button = /^button-(\d+)$/.exec(normalized)
  if (button) {
    return t('bindings.device.button', { number: button[1] })
  }

  const hat = /^hat-(\d+)-(up|up-right|right|down-right|down|down-left|left|up-left)$/.exec(normalized)
  if (hat) {
    return t('bindings.device.hatInput', { number: hat[1], direction: t(hatDirections[hat[2] as HatDirection]) })
  }

  return ''
}

function labelForInputPath(inputPath: string) {
  return inputPath.trim() || t('bindings.device.noInput')
}

// The label saved with a binding: English, as the backend captures it
// ("Button 3", "HAT 1 Up Right"); the layer reads and compares it.
function savedInputLabel(inputPath: string) {
  const normalized = inputPath.trim()
  const button = /^button-(\d+)$/.exec(normalized)
  if (button) {
    return `Button ${button[1]}` // i18n-ignore
  }

  const hat = /^hat-(\d+)-(up|up-right|right|down-right|down|down-left|left|up-left)$/.exec(normalized)
  if (hat) {
    const direction = hat[2]
      .split('-')
      .map((part) => part[0].toUpperCase() + part.slice(1))
      .join(' ')
    return `HAT ${hat[1]} ${direction}`
  }

  return normalized
}

function deviceCapabilityLabel(device: InputDeviceInfo) {
  return t('bindings.device.capabilities', {
    buttons: t('bindings.device.buttonCount', { count: device.buttonCount }),
    hats: t('bindings.device.hatCount', { count: device.hatCount }),
  })
}


function updateCaptureCountdown() {
  captureSecondsRemaining.value = Math.max(0, Math.ceil((captureDeadline - Date.now()) / 1_000))
}

function startCaptureUi() {
  captureDeadline = Date.now() + CAPTURE_TIMEOUT_MS
  captureSecondsRemaining.value = CAPTURE_TIMEOUT_MS / 1_000
  canCancelCapture.value = false
  cancelRequested.value = false
  captureCountdownIntervalId = window.setInterval(updateCaptureCountdown, 250)
  captureCancelDelayId = window.setTimeout(() => {
    if (capturing.value && !cancelRequested.value) {
      canCancelCapture.value = true
    }
  }, CAPTURE_CANCEL_DEBOUNCE_MS)
}

function stopCaptureUi() {
  if (captureCountdownIntervalId !== null) {
    window.clearInterval(captureCountdownIntervalId)
    captureCountdownIntervalId = null
  }
  if (captureCancelDelayId !== null) {
    window.clearTimeout(captureCancelDelayId)
    captureCancelDelayId = null
  }
  canCancelCapture.value = false
  captureSecondsRemaining.value = 0
}

function onKeydown(event: KeyboardEvent) {
  if (event.key !== 'Escape' || !capturing.value) {
    return
  }

  // Capture before the bindings page's own Escape listener so this key stops
  // listening without also navigating away from the page.
  event.preventDefault()
  event.stopImmediatePropagation()
  void cancelCapture()
}

async function cancelCapture() {
  if (!capturing.value || cancelRequested.value) {
    return
  }

  cancelRequested.value = true
  canCancelCapture.value = false
  status.value = t('bindings.device.status.canceling')
  try {
    await cancelDeviceBindingCapture()
  } catch (error) {
    cancelRequested.value = false
    canCancelCapture.value = true
    status.value = error instanceof Error
      ? t('bindings.device.status.cancelFailedWith', { message: error.message })
      : t('bindings.device.status.cancelFailed')
  }
}

function updateRefreshStatus() {
  if (lastRefreshFailed.value) status.value = lastRefreshError.value
  else if (devices.value.length === 0) status.value = t('bindings.device.status.noDevices')
}

async function refreshDevices(options: { silent?: boolean } = {}) {
  if (!options.silent) status.value = ''
  await refreshInputDevices({ showLoading: !options.silent })
  if (!options.silent) updateRefreshStatus()
}

async function captureBinding() {
  if (capturing.value) {
    return
  }
  const device = selectedDevice.value
  if (!device) {
    status.value = t('bindings.device.status.selectFirst')
    return
  }

  capturing.value = true
  manualInputOpen.value = false
  pauseInputDeviceDiscovery()
  startCaptureUi()
  status.value = t('bindings.device.status.listening', { device: device.deviceName })

  try {
    const heldModifiers: InputModifier[] = []
    let binding = await captureDeviceBinding(device.deviceGuid, CAPTURE_TIMEOUT_MS)
    while (binding && !props.modifierEditor && !cancelRequested.value) {
      const captured: DeviceBinding = { type: 'device', deviceGuid: binding.deviceGuid, inputPath: binding.inputPath }
      const modifier = declaredModifiers.value.find((declared) => isDeclaredModifier(captured, [declared]))
      if (!modifier) break
      // The capture ignores inputs held when it starts, so the modifier, still
      // held, does not end the next one.
      if (!heldModifiers.includes(modifier)) heldModifiers.push(modifier)
      status.value = t('bindings.modifiers.captureHeld', { modifiers: heldModifiers.map(modifierLabel).join(' + ') })
      const remaining = captureDeadline - Date.now()
      binding = remaining > 0 ? await captureDeviceBinding(device.deviceGuid, remaining) : null
    }
    if (!binding) {
      status.value = cancelRequested.value
        ? t('bindings.device.status.canceled')
        : t('bindings.device.status.timedOut')
      return
    }

    // A capture records the modifiers held for it, as DCS does: it replaces
    // those the binding required before on the captured device (a manual pick
    // keeps them). It reads only that device, so it cannot see a modifier held
    // on another one: those stay as they were.
    const capturedDevice = binding.deviceGuid.trim().toLowerCase()
    const otherDevices = (props.modelValue.modifiers ?? []).filter(
      (required) => required.deviceGuid.trim().toLowerCase() !== capturedDevice,
    )
    let next: DeviceBinding = preserveBindingSound<DeviceBinding>(props.modelValue, {
      type: 'device',
      deviceGuid: binding.deviceGuid,
      productGuid: binding.productGuid,
      deviceName: binding.deviceName,
      inputPath: binding.inputPath,
      inputLabel: binding.inputLabel,
    })
    delete next.modifiers
    for (const modifier of [...otherDevices, ...heldModifiers]) next = withBindingModifier(next, modifier, true)
    emit('update:modelValue', next)
    status.value = t('bindings.device.status.captured', { device: binding.deviceName, input: translatedInputLabel(binding.inputPath) || binding.inputLabel })
  } catch (error) {
    status.value = errorText(error, t('bindings.device.status.captureFailed'))
  } finally {
    capturing.value = false
    resumeInputDeviceDiscovery()
    void refreshInputDevices()
    stopCaptureUi()
    cancelRequested.value = false
  }
}

function selectDevice(deviceGuid: string) {
  const device = devices.value.find((entry) => entry.deviceGuid === deviceGuid)
  manualInputOpen.value = false
  emit('update:modelValue', {
    ...props.modelValue,
    deviceGuid,
    productGuid: device?.productGuid ?? '',
    deviceName: device?.deviceName ?? '',
    inputPath: '',
    inputLabel: '',
  })
  status.value = device ? t('bindings.device.status.selected', { device: device.deviceName }) : ''
}

function assignManualInput(inputPath: string) {
  const device = selectedDevice.value
  const input = manualInputOptions.value.find((option) => option.path === inputPath)
  if (!device || !input) return

  emit('update:modelValue', preserveBindingSound(props.modelValue, {
    type: 'device',
    deviceGuid: device.deviceGuid,
    productGuid: device.productGuid,
    deviceName: device.deviceName,
    inputPath: input.path,
    inputLabel: savedInputLabel(input.path),
  }))
  manualInputOpen.value = false
  status.value = t('bindings.device.status.assigned', { device: device.deviceName, input: input.label })
}
</script>

<template>
  <div class="mt-4 space-y-3">
    <div class="grid gap-3 lg:grid-cols-[minmax(260px,480px)_minmax(260px,360px)]">
      <label class="block min-w-0">
        <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.device.joystickDevice') }}</span>
        <select
          class="app-input h-11 w-full rounded-[0.75rem] px-4 py-2.5 text-sm"
          :disabled="loading || capturing"
          :value="modelValue.deviceGuid"
          @change="selectDevice(($event.target as HTMLSelectElement).value)"
        >
          <option value="">{{ loading ? t('bindings.device.scanning') : t('bindings.device.selectDevice') }}</option>
          <option v-if="isBoundDeviceDisconnected" :value="modelValue.deviceGuid">
            {{ t('bindings.device.disconnectedOption', { name: disconnectedDeviceName }) }}
          </option>
          <option v-for="device in devices" :key="device.deviceGuid" :value="device.deviceGuid">
            {{ device.deviceName }} ({{ deviceCapabilityLabel(device) }})
          </option>
        </select>
      </label>

      <div>
        <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.device.assignedInput') }}</span>
        <div
          class="app-readonly-field flex h-11 min-w-0 items-center rounded-[0.75rem] p-1 text-sm"
          :aria-readonly="manualInputOpen ? undefined : 'true'"
        >
          <select
            v-if="manualInputOpen"
            class="app-input manual-input-select min-w-0 flex-1 self-stretch rounded-[0.55rem] border-0 px-3 py-1.5 outline-none"
            :value="modelValue.inputPath"
            :aria-label="t('bindings.device.manualAria')"
            @change="assignManualInput(($event.target as HTMLSelectElement).value)"
          >
            <option value="">{{ t('bindings.device.selectInput') }}</option>
            <option v-for="input in manualInputOptions" :key="input.path" :value="input.path">
              {{ input.label }}
            </option>
          </select>
          <span v-else class="min-w-0 flex-1 truncate px-3">{{ inputLabel }}</span>
          <button
            class="button-secondary shrink-0 rounded-[0.55rem] px-2.5 py-1.5 text-xs font-medium disabled:cursor-not-allowed disabled:opacity-50"
            type="button"
            :disabled="!selectedDevice || capturing"
            :title="selectedDevice ? t('bindings.device.manualHint') : t('bindings.device.manualHintNoDevice')"
            @click="manualInputOpen = !manualInputOpen"
          >
            {{ manualInputOpen ? t('common.close') : t('bindings.device.manual') }}
          </button>
        </div>
      </div>
    </div>

    <div
      v-if="isBoundDeviceDisconnected"
      class="rounded-[0.9rem] border px-4 py-3 text-sm leading-6 chip-warning"
      style="border-color: var(--app-border)"
    >
      <div class="flex items-start gap-3">
        <svg aria-hidden="true" class="mt-0.5 h-4 w-4 shrink-0" viewBox="0 0 20 20" fill="currentColor">
          <path fill-rule="evenodd" d="M10 2.5c.44 0 .85.23 1.08.62l6.63 11.3A1.25 1.25 0 0 1 16.63 16H3.37a1.25 1.25 0 0 1-1.08-1.88l6.63-11.3A1.25 1.25 0 0 1 10 2.5Zm0 4a.75.75 0 0 0-.75.75v3.5a.75.75 0 0 0 1.5 0v-3.5A.75.75 0 0 0 10 6.5Zm0 7.25a1 1 0 1 0 0-2 1 1 0 0 0 0 2Z" clip-rule="evenodd" />
        </svg>
        <div>
          <p class="font-medium">{{ t('bindings.device.disconnectedTitle') }}</p>
          <p class="mt-1">
            {{ t('bindings.device.disconnectedBody', { device: deviceName, input: inputLabel }) }}
          </p>
        </div>
      </div>
    </div>

    <div class="flex flex-wrap items-center gap-3">
      <button
        class="rounded-[0.75rem] px-4 py-2 text-sm font-medium transition disabled:cursor-not-allowed disabled:opacity-50"
        :class="capturing && canCancelCapture ? 'button-secondary' : 'button-accent'"
        :disabled="(!capturing && !selectedDevice) || (capturing && !canCancelCapture)"
        type="button"
        @click="capturing ? void cancelCapture() : void captureBinding()"
      >
        {{ captureButtonLabel }}
      </button>
      <button
        class="button-secondary rounded-[0.75rem] px-4 py-2 text-sm font-medium transition disabled:cursor-not-allowed disabled:opacity-50"
        :disabled="loading || capturing"
        type="button"
        @click="void refreshDevices()"
      >
        {{ t('bindings.device.refresh') }}
      </button>
      <button
        class="button-secondary rounded-[0.75rem] px-4 py-2 text-sm font-medium transition"
        type="button"
        @click="metadataOpen = true"
      >
        {{ t('bindings.device.metadata') }}
      </button>
    </div>

    <p v-if="status" class="text-sm text-muted">{{ status }}</p>

    <div v-if="metadataOpen" class="fixed inset-0 z-50 flex items-center justify-center bg-black/45 px-4 py-6 backdrop-blur-sm">
      <div class="w-full max-w-[680px] rounded-[1.25rem] border p-5 surface-panel-strong">
        <div class="flex flex-wrap items-start justify-between gap-4">
          <div>
            <p class="eyebrow text-xs uppercase tracking-[0.24em]">{{ t('bindings.device.metadataTitle') }}</p>
            <h2 class="mt-2 text-xl font-semibold tracking-tight">{{ deviceName }}</h2>
          </div>
          <button class="button-secondary rounded-[0.75rem] px-4 py-2 text-sm font-medium" type="button" @click="metadataOpen = false">
            {{ t('common.close') }}
          </button>
        </div>

        <dl class="mt-5 grid gap-3 text-sm sm:grid-cols-2">
          <div>
            <dt class="text-muted">{{ t('bindings.device.deviceGuid') }}</dt>
            <dd class="mt-1 break-all font-mono text-xs">{{ modelValue.deviceGuid || t('bindings.device.unassigned') }}</dd>
          </div>
          <div>
            <dt class="text-muted">{{ t('bindings.device.connectionStatus') }}</dt>
            <dd class="mt-1 text-xs">{{ isBoundDeviceDisconnected ? t('bindings.device.disconnected') : (modelValue.deviceGuid ? t('bindings.device.connected') : t('bindings.device.unassigned')) }}</dd>
          </div>
          <div>
            <dt class="text-muted">{{ t('bindings.device.productGuid') }}</dt>
            <dd class="mt-1 break-all font-mono text-xs">{{ modelValue.productGuid || selectedDevice?.productGuid || t('bindings.device.unavailable') }}</dd>
          </div>
          <div>
            <dt class="text-muted">{{ t('bindings.device.inputPath') }}</dt>
            <dd class="mt-1 break-all font-mono text-xs">{{ modelValue.inputPath || t('bindings.device.unassigned') }}</dd>
          </div>
          <div>
            <dt class="text-muted">{{ t('bindings.device.inputLabel') }}</dt>
            <dd class="mt-1 break-all font-mono text-xs">{{ inputLabel }}</dd>
          </div>
        </dl>
      </div>
    </div>
  </div>
</template>
