<script setup lang="ts">
import { computed } from 'vue'

import CropFillFields from './CropFillFields.vue'
import { t, type MessageKey } from '../i18n/index.ts'
import { cropLimits, cropPresetIds, cropPresets, cropRetained, type CropPresetId, type CropSettings } from '../lib/model'

// Shared Performance Crop editor for the Default Profile and each custom
// profile. Fields mutate the passed-in reactive `settings` object directly.
const props = defineProps<{
  settings: CropSettings
}>()

const presetLabels: Record<CropPresetId, MessageKey> = {
  mild: 'crop.fields.presets.mild',
  cockpit: 'crop.fields.presets.cockpit',
  simRacing: 'crop.fields.presets.simRacing',
}

// Presets set distinct top and bottom values, so they unlink the two.
function applyPreset(preset: CropPresetId) {
  Object.assign(props.settings, cropPresets[preset], { linked: false })
}

function presetActive(preset: CropPresetId) {
  return Object.entries(cropPresets[preset]).every(
    ([key, value]) => props.settings[key as keyof CropSettings] === value,
  )
}

// Linked: one control sets the top and the bottom together.
const linked = computed({
  get: () => props.settings.linked,
  set: (value: boolean) => {
    props.settings.linked = value
    if (value) props.settings.bottom = props.settings.top
  },
})

const vertical = computed({
  get: () => props.settings.top,
  set: (value: number) => {
    props.settings.top = value
    props.settings.bottom = value
  },
})

// Whole percent for the readouts; the diagram uses the exact values.
const retained = computed(() => cropRetained(props.settings))
const percent = (fraction: number) => Math.round(fraction * 100)

// Each eye drawn as a 100 x 100 box: outer is the left eye's left edge and
// the right eye's right edge, inner the nose side of each.
function edge(value: number) {
  return Number.isFinite(value) ? Math.min(cropLimits.max, Math.max(cropLimits.min, value)) : 0
}
const keptRects = computed(() => {
  const top = edge(props.settings.top)
  const height = 100 - top - edge(props.settings.bottom)
  const width = 100 - edge(props.settings.outer) - edge(props.settings.inner)
  return [
    { key: 'left', offset: 0, x: edge(props.settings.outer), y: top, width, height, label: t('crop.fields.result.leftEye') },
    { key: 'right', offset: 112, x: edge(props.settings.inner), y: top, width, height, label: t('crop.fields.result.rightEye') },
  ]
})
</script>

<template>
  <div class="space-y-3">
    <div class="flex flex-wrap items-center justify-between gap-3 rounded-[1rem] border px-4 py-3 surface-panel-soft">
      <div>
        <p class="eyebrow flex items-center gap-1.5 text-xs uppercase tracking-[0.18em]">
          {{ t('crop.fields.presets.heading') }}
          <span class="restart-required-mark" :title="t('crop.restartNote')">&#8635;</span>
        </p>
        <p class="mt-1 text-xs text-muted">{{ t('crop.fields.presets.intro') }}</p>
      </div>
      <div class="flex flex-wrap gap-2">
        <button
          v-for="preset in cropPresetIds"
          :key="preset"
          class="rounded-[0.65rem] border px-3 py-1.5 text-xs font-semibold"
          :class="presetActive(preset) ? 'button-accent' : 'button-secondary'"
          type="button"
          :title="t('crop.fields.presets.buttonTitle')"
          @click="applyPreset(preset)"
        >
          {{ t(presetLabels[preset]) }}
        </button>
      </div>
    </div>

    <div class="grid gap-3 xl:grid-cols-3">
      <div class="space-y-3 rounded-[1rem] border p-4 surface-panel-soft xl:col-span-2">
        <div class="flex flex-wrap items-center justify-between gap-3">
          <p class="eyebrow flex items-center gap-1.5 text-xs uppercase tracking-[0.18em]">
            {{ t('crop.fields.edges') }}
            <span class="restart-required-mark" :title="t('crop.restartNote')">&#8635;</span>
          </p>
          <label class="inline-flex cursor-pointer items-center gap-2 text-sm font-medium" :title="t('crop.fields.linked.help')">
            <input v-model="linked" class="h-4 w-4 accent-depthxr-copper" type="checkbox" />
            {{ t('crop.fields.linked.label') }}
          </label>
        </div>

        <template v-if="settings.linked">
          <label class="block">
            <span class="flex flex-wrap items-center justify-between gap-2 text-sm font-medium">
              <span class="flex items-center gap-1.5">
                {{ t('crop.fields.vertical.label') }}
                <span :title="t('crop.fields.vertical.help')" class="cursor-help select-none text-xs text-muted">ⓘ</span>
              </span>
            </span>
            <span class="mt-2 flex items-center gap-3">
              <input v-model.number="vertical" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t('crop.fields.vertical.label')" type="range" :min="cropLimits.min" :max="cropLimits.max" step="1" />
              <input v-model.number="vertical" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fields.valueLabel', { edge: t('crop.fields.vertical.label') })" type="number" :min="cropLimits.min" :max="cropLimits.max" step="0.5" />
            </span>
          </label>
        </template>
        <template v-else>
          <label class="block">
            <span class="flex items-center gap-1.5 text-sm font-medium">
              {{ t('crop.fields.top.label') }}
              <span :title="t('crop.fields.top.help')" class="cursor-help select-none text-xs text-muted">ⓘ</span>
            </span>
            <span class="mt-2 flex items-center gap-3">
              <input v-model.number="settings.top" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t('crop.fields.top.label')" type="range" :min="cropLimits.min" :max="cropLimits.max" step="1" />
              <input v-model.number="settings.top" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fields.valueLabel', { edge: t('crop.fields.top.label') })" type="number" :min="cropLimits.min" :max="cropLimits.max" step="0.5" />
            </span>
          </label>
          <label class="block">
            <span class="flex items-center gap-1.5 text-sm font-medium">
              {{ t('crop.fields.bottom.label') }}
              <span :title="t('crop.fields.bottom.help')" class="cursor-help select-none text-xs text-muted">ⓘ</span>
            </span>
            <span class="mt-2 flex items-center gap-3">
              <input v-model.number="settings.bottom" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t('crop.fields.bottom.label')" type="range" :min="cropLimits.min" :max="cropLimits.max" step="1" />
              <input v-model.number="settings.bottom" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fields.valueLabel', { edge: t('crop.fields.bottom.label') })" type="number" :min="cropLimits.min" :max="cropLimits.max" step="0.5" />
            </span>
          </label>
        </template>

        <label class="block">
          <span class="flex items-center gap-1.5 text-sm font-medium">
            {{ t('crop.fields.outer.label') }}
            <span :title="t('crop.fields.outer.help')" class="cursor-help select-none text-xs text-muted">ⓘ</span>
          </span>
          <span class="mt-2 flex items-center gap-3">
            <input v-model.number="settings.outer" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t('crop.fields.outer.label')" type="range" :min="cropLimits.min" :max="cropLimits.max" step="1" />
            <input v-model.number="settings.outer" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fields.valueLabel', { edge: t('crop.fields.outer.label') })" type="number" :min="cropLimits.min" :max="cropLimits.max" step="0.5" />
          </span>
        </label>
        <p class="text-xs text-muted">{{ t('crop.fields.percentOfImage') }}</p>

        <details class="section-disclosure border-t pt-3" style="border-color: var(--app-border)" :open="settings.inner > 0">
          <summary class="flex items-center gap-2">
            <svg aria-hidden="true" class="section-chevron h-3.5 w-3.5" viewBox="0 0 20 20" fill="currentColor">
              <path fill-rule="evenodd" d="M7.2 14.8a1 1 0 0 1 0-1.4L10.6 10 7.2 6.6a1 1 0 1 1 1.4-1.4l4.1 4.1a1 1 0 0 1 0 1.4l-4.1 4.1a1 1 0 0 1-1.4 0Z" clip-rule="evenodd" />
            </svg>
            <span class="eyebrow text-xs uppercase tracking-[0.18em]">{{ t('crop.fields.advanced') }}</span>
          </summary>
          <label class="mt-3 block">
            <span class="flex items-center gap-1.5 text-sm font-medium">
              {{ t('crop.fields.inner.label') }}
              <span :title="t('crop.fields.inner.help')" class="cursor-help select-none text-xs text-muted">ⓘ</span>
            </span>
            <span class="mt-2 flex items-center gap-3">
              <input v-model.number="settings.inner" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t('crop.fields.inner.label')" type="range" :min="cropLimits.min" :max="cropLimits.max" step="1" />
              <input v-model.number="settings.inner" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fields.valueLabel', { edge: t('crop.fields.inner.label') })" type="number" :min="cropLimits.min" :max="cropLimits.max" step="0.5" />
            </span>
            <span class="mt-1 block text-xs leading-5 text-muted">{{ t('crop.fields.inner.help') }}</span>
          </label>
        </details>
      </div>

      <div class="rounded-[1rem] border p-4 surface-panel-soft">
        <p class="eyebrow text-xs uppercase tracking-[0.18em]">{{ t('crop.fields.result.heading') }}</p>
        <svg class="mt-3 w-full max-w-[16rem]" viewBox="-2 -2 216 104" role="img" :aria-label="t('crop.fields.result.diagram')">
          <g v-for="rect in keptRects" :key="rect.key" :transform="`translate(${rect.offset} 0)`">
            <title>{{ rect.label }}</title>
            <rect x="0" y="0" width="100" height="100" rx="6" fill="#000" stroke="var(--app-border-strong)" stroke-width="1.5" />
            <rect :x="rect.x" :y="rect.y" :width="rect.width" :height="rect.height" rx="3" fill="var(--app-accent-soft)" stroke="var(--app-accent)" stroke-width="1.5" />
          </g>
        </svg>
        <p class="mt-3 text-sm font-medium tabular-nums">{{ t('crop.fields.result.kept', { width: percent(retained.horizontal), height: percent(retained.vertical) }) }}</p>
        <p class="mt-1 text-sm font-medium tabular-nums">{{ t('crop.fields.result.pixels', { percent: percent(retained.pixels) }) }}</p>
        <p class="mt-2 text-xs leading-5 text-muted">{{ t('crop.fields.result.note') }}</p>
      </div>
    </div>

    <CropFillFields :settings="settings" />
  </div>
</template>
