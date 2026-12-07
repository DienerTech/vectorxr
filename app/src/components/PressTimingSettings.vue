<script setup lang="ts">
import { computed } from 'vue'

import { t } from '../i18n/index.ts'
import {
  defaultDoublePressMs,
  defaultLongPressMs,
  doublePressMsRange,
  longPressMsRange,
  type VectorXRConfig,
} from '../lib/model'

// Settings > Core: the long-press threshold and the double-press window every
// long or double binding uses. A config keeps a duration only when it differs
// from its default.
const props = defineProps<{
  config: VectorXRConfig
}>()

function duration(key: 'longPressMs' | 'doublePressMs', fallback: number) {
  return computed({
    get: () => props.config.core[key] ?? fallback,
    set: (value: number) => {
      if (value === fallback) delete props.config.core[key]
      else props.config.core[key] = value
    },
  })
}

const longPressMs = duration('longPressMs', defaultLongPressMs)
const doublePressMs = duration('doublePressMs', defaultDoublePressMs)

const rows = computed(() => [
  { key: 'long', label: t('bindings.pressTiming.long'), model: longPressMs, range: longPressMsRange, step: 50 },
  { key: 'double', label: t('bindings.pressTiming.double'), model: doublePressMs, range: doublePressMsRange, step: 25 },
])
</script>

<template>
  <section id="press-timing" class="mt-5 scroll-mt-4 border-t pt-4" style="border-color: var(--app-border)">
    <p class="eyebrow text-xs font-semibold uppercase tracking-[0.24em]">{{ t('bindings.pressTiming.heading') }}</p>
    <p class="mt-1 max-w-3xl text-xs leading-5 text-muted">{{ t('bindings.pressTiming.description') }}</p>
    <div class="mt-3 space-y-3">
      <label v-for="row in rows" :key="row.key" class="flex items-center gap-3">
        <span class="w-44 shrink-0 text-sm font-medium">{{ row.label }}</span>
        <input
          v-model.number="row.model.value"
          :aria-label="row.label"
          class="h-2 flex-1 cursor-pointer accent-depthxr-copper"
          type="range"
          :min="row.range.min"
          :max="row.range.max"
          :step="row.step"
        />
        <span class="w-16 text-right font-mono text-sm">{{ t('bindings.pressTiming.ms', { ms: row.model.value }) }}</span>
      </label>
    </div>
  </section>
</template>
