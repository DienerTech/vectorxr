<script setup lang="ts">
import DeviceBindingEditor from './DeviceBindingEditor.vue'
import { t } from '../i18n/index.ts'
import {
  deviceBindingAsModifier,
  forEachConfigBinding,
  modifierAsDeviceBinding,
  removeDeclaredModifier,
  sameModifierInput,
  type DeviceBinding,
  type InputModifier,
  type VectorXRConfig,
} from '../lib/model'

// Settings > Core: the device buttons declared modifiers, as in DCS. A
// binding can then require some of them held (its own editor lists them).
const props = defineProps<{
  config: VectorXRConfig
}>()

function modifiers(): InputModifier[] {
  return props.config.core.modifiers ?? []
}

function addModifier() {
  props.config.core.modifiers = [...modifiers(), { deviceGuid: '', inputPath: '' }]
}

// A changed button: the bindings that required the old one require the new.
function updateModifier(index: number, binding: DeviceBinding) {
  const previous = modifiers()[index]
  const next = deviceBindingAsModifier(binding)
  props.config.core.modifiers = modifiers().map((modifier, position) => (position === index ? next : modifier))
  if (!previous?.deviceGuid || !previous.inputPath) return
  const retarget = (bound: { modifiers?: InputModifier[] }) => {
    if (!bound.modifiers?.some((required) => sameModifierInput(required, previous))) return undefined
    return { ...bound, modifiers: bound.modifiers.map((required) => (sameModifierInput(required, previous) ? { ...next } : required)) }
  }
  forEachConfigBinding(props.config.core, (bound) => retarget(bound) as typeof bound | undefined)
  forEachConfigBinding(props.config.modules, (bound) => retarget(bound) as typeof bound | undefined)
}

function removeModifier(index: number) {
  const modifier = modifiers()[index]
  if (!modifier) return
  if (!modifier.deviceGuid || !modifier.inputPath) {
    const remaining = modifiers().filter((_, position) => position !== index)
    if (remaining.length > 0) props.config.core.modifiers = remaining
    else delete props.config.core.modifiers
    return
  }
  removeDeclaredModifier(props.config, modifier)
}
</script>

<template>
  <section class="mt-5 border-t pt-4" style="border-color: var(--app-border)">
    <div class="mb-3 flex flex-wrap items-center justify-between gap-3">
      <div>
        <p class="eyebrow text-xs font-semibold uppercase tracking-[0.24em]">{{ t('bindings.modifiers.heading') }}</p>
        <p class="mt-1 max-w-3xl text-xs leading-5 text-muted">{{ t('bindings.modifiers.description') }}</p>
      </div>
      <button class="button-secondary rounded-[0.75rem] px-3 py-1.5 text-xs font-medium" type="button" @click="addModifier">
        {{ t('bindings.modifiers.add') }}
      </button>
    </div>

    <p v-if="modifiers().length === 0" class="rounded-[0.75rem] border border-dashed px-4 py-3 text-sm surface-panel-strong">
      {{ t('bindings.modifiers.none') }}
    </p>

    <div v-else class="space-y-3">
      <div
        v-for="(modifier, index) in modifiers()"
        :key="index"
        class="rounded-[1rem] border p-4 surface-panel-soft"
      >
        <div class="flex items-start justify-between gap-3">
          <p class="text-sm font-semibold tracking-tight">{{ t('bindings.modifiers.numbered', { number: index + 1 }) }}</p>
          <button class="button-secondary shrink-0 rounded-[0.7rem] px-3 py-1.5 text-xs font-medium" type="button" @click="removeModifier(index)">
            {{ t('common.remove') }}
          </button>
        </div>
        <DeviceBindingEditor
          modifier-editor
          :model-value="modifierAsDeviceBinding(modifier)"
          @update:model-value="updateModifier(index, $event)"
        />
      </div>
    </div>
  </section>
</template>
