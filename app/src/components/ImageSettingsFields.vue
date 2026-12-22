<script setup lang="ts">
import { computed } from 'vue'

import { t, type MessageKey } from '../i18n/index.ts'
import { imageLimits, imageNeutral, imageSettingsNeutral, type ImageSettingKey, type ImageSettings } from '../lib/model'

// Shared Sharpening & Color editor for the Default Profile and each custom
// profile. Fields mutate the passed-in reactive `settings` object directly.
// `sharpeningUnavailable`: one line per running game in which sharpening
// cannot be applied right now, shown under the Sharpness slider.
const props = defineProps<{
  settings: ImageSettings
  sharpeningUnavailable?: string[]
}>()

interface Row { key: ImageSettingKey; label: MessageKey; help: MessageKey }

const sharpeningRows: Row[] = [
  { key: 'sharpness', label: 'image.fields.sharpness.label', help: 'image.fields.sharpness.help' },
]
const colorRows: Row[] = [
  { key: 'brightness', label: 'image.fields.brightness.label', help: 'image.fields.brightness.help' },
  { key: 'contrast', label: 'image.fields.contrast.label', help: 'image.fields.contrast.help' },
  { key: 'saturation', label: 'image.fields.saturation.label', help: 'image.fields.saturation.help' },
]
const balanceRows: Row[] = [
  { key: 'gainRed', label: 'image.fields.gainRed.label', help: 'image.fields.balance.help' },
  { key: 'gainGreen', label: 'image.fields.gainGreen.label', help: 'image.fields.balance.help' },
  { key: 'gainBlue', label: 'image.fields.gainBlue.label', help: 'image.fields.balance.help' },
]
const groups: Array<{ id: string; heading: MessageKey; rows: Row[] }> = [
  { id: 'sharpening', heading: 'image.fields.sharpening.heading', rows: sharpeningRows },
  { id: 'color', heading: 'image.fields.color.heading', rows: colorRows },
]

const neutral = computed(() => imageSettingsNeutral(props.settings))
// Open when a gain is already set, so a changed value is never hidden.
const balanceOpen = balanceRows.some((row) => props.settings[row.key] !== imageNeutral[row.key])

function atNeutral(key: ImageSettingKey) {
  return props.settings[key] === imageNeutral[key]
}

function reset(key: ImageSettingKey) {
  props.settings[key] = imageNeutral[key]
}

function resetAll() {
  Object.assign(props.settings, imageNeutral)
}

// Sharpening reads Off at 0; the others show their number.
function valueText(key: ImageSettingKey) {
  const value = props.settings[key]
  return key === 'sharpness' && value === 0 ? t('image.fields.sharpness.off') : String(value)
}
</script>

<template>
  <div class="space-y-3">
    <div class="flex flex-wrap items-center justify-between gap-3 rounded-[1rem] border px-4 py-3 surface-panel-soft">
      <p class="text-xs leading-5 text-muted">
        {{ neutral ? t('image.fields.neutralNote') : t('image.fields.scaleNote') }}
      </p>
      <button
        type="button"
        class="button-secondary rounded-[0.65rem] border px-3 py-1.5 text-xs font-semibold disabled:cursor-not-allowed disabled:opacity-50"
        :disabled="neutral"
        :title="t('image.fields.resetAllTitle')"
        @click="resetAll"
      >
        {{ t('image.fields.resetAll') }}
      </button>
    </div>

    <div class="grid gap-3 xl:grid-cols-2">
      <div v-for="group in groups" :key="group.id" class="space-y-3 rounded-[1rem] border p-4 surface-panel-soft">
        <p class="eyebrow text-xs uppercase tracking-[0.18em]">{{ t(group.heading) }}</p>

        <div v-for="row in group.rows" :key="row.key">
          <div class="flex flex-wrap items-center justify-between gap-2 text-sm font-medium">
            <span>{{ t(row.label) }}</span>
            <span class="flex items-center gap-2">
              <output class="text-sm font-semibold tabular-nums">{{ valueText(row.key) }}</output>
              <button
                type="button"
                class="button-secondary rounded-[0.55rem] px-2.5 py-1 text-xs font-medium disabled:cursor-not-allowed disabled:opacity-50"
                :disabled="atNeutral(row.key)"
                :aria-label="t('image.fields.resetSetting', { setting: t(row.label) })"
                :title="t('image.fields.resetSetting', { setting: t(row.label) })"
                @click="reset(row.key)"
              >
                {{ t('common.reset') }}
              </button>
            </span>
          </div>
          <div class="mt-2 flex items-center gap-3">
            <input v-model.number="settings[row.key]" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t(row.label)" type="range" :min="imageLimits.min" :max="imageLimits.max" step="1" />
            <input v-model.number="settings[row.key]" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('image.fields.valueLabel', { setting: t(row.label) })" type="number" :min="imageLimits.min" :max="imageLimits.max" step="1" />
          </div>
          <p class="mt-1 text-xs leading-5 text-muted">{{ t(row.help) }}</p>
        </div>

        <template v-if="group.id === 'sharpening'">
          <p v-for="notice in sharpeningUnavailable ?? []" :key="notice" class="chip-warning rounded-[0.65rem] px-3 py-2 text-xs leading-5" role="status">
            {{ notice }}
          </p>
          <p class="text-xs leading-5 text-muted" role="note">
            {{ t('image.fields.frameGenNote') }}
          </p>
        </template>

        <details v-if="group.id === 'color'" class="section-disclosure border-t pt-3" style="border-color: var(--app-border)" :open="balanceOpen">
          <summary class="flex items-center gap-2">
            <svg aria-hidden="true" class="section-chevron h-3.5 w-3.5" viewBox="0 0 20 20" fill="currentColor">
              <path fill-rule="evenodd" d="M7.2 14.8a1 1 0 0 1 0-1.4L10.6 10 7.2 6.6a1 1 0 1 1 1.4-1.4l4.1 4.1a1 1 0 0 1 0 1.4l-4.1 4.1a1 1 0 0 1-1.4 0Z" clip-rule="evenodd" />
            </svg>
            <span class="eyebrow text-xs uppercase tracking-[0.18em]">{{ t('image.fields.balance.heading') }}</span>
          </summary>
          <p class="mt-2 text-xs leading-5 text-muted">{{ t('image.fields.balance.help') }}</p>
          <div v-for="row in balanceRows" :key="row.key" class="mt-3">
            <div class="flex flex-wrap items-center justify-between gap-2 text-sm font-medium">
              <span>{{ t(row.label) }}</span>
              <span class="flex items-center gap-2">
                <output class="text-sm font-semibold tabular-nums">{{ valueText(row.key) }}</output>
                <button
                  type="button"
                  class="button-secondary rounded-[0.55rem] px-2.5 py-1 text-xs font-medium disabled:cursor-not-allowed disabled:opacity-50"
                  :disabled="atNeutral(row.key)"
                  :aria-label="t('image.fields.resetSetting', { setting: t(row.label) })"
                  :title="t('image.fields.resetSetting', { setting: t(row.label) })"
                  @click="reset(row.key)"
                >
                  {{ t('common.reset') }}
                </button>
              </span>
            </div>
            <div class="mt-2 flex items-center gap-3">
              <input v-model.number="settings[row.key]" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="t(row.label)" type="range" :min="imageLimits.min" :max="imageLimits.max" step="1" />
              <input v-model.number="settings[row.key]" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('image.fields.valueLabel', { setting: t(row.label) })" type="number" :min="imageLimits.min" :max="imageLimits.max" step="1" />
            </div>
          </div>
        </details>
      </div>
    </div>
  </div>
</template>
