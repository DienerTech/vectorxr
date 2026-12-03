<script lang="ts">
import type { InputModifier as PendingModifier } from '../lib/model'

// By config, outside the component: a modifier whose device was just changed
// keeps its old button here until one is captured, even when the tab is left
// in between (which unmounts the editor).
const pendingSources = new WeakMap<object, Map<number, PendingModifier>>()
</script>

<script setup lang="ts">
import { toRaw } from 'vue'
import DeviceBindingEditor from './DeviceBindingEditor.vue'
import { t } from '../i18n/index.ts'
import {
  deviceBindingAsModifier,
  forEachConfigBinding,
  modifierAsDeviceBinding,
  removeDeclaredModifier,
  sameModifierInput,
  type DeviceBinding,
  type KeyboardBinding,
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

function complete(modifier: InputModifier | undefined): modifier is InputModifier {
  return !!modifier?.deviceGuid.trim() && !!modifier.inputPath.trim()
}

// A modifier whose device was just changed has no button until one is
// captured: its old button, to hand its bindings to the new one.
function retargetFrom(): Map<number, InputModifier> {
  const config = toRaw(props.config)
  let sources = pendingSources.get(config)
  if (!sources) {
    sources = new Map()
    pendingSources.set(config, sources)
  }
  return sources
}

// A changed button: the bindings that required the old one require the new.
function updateModifier(index: number, binding: DeviceBinding) {
  const previous = modifiers()[index]
  const next = deviceBindingAsModifier(binding)
  props.config.core.modifiers = modifiers().map((modifier, position) => (position === index ? next : modifier))
  const source = complete(previous) ? previous : retargetFrom().get(index)
  if (!complete(next)) {
    if (source) retargetFrom().set(index, source)
    return
  }
  retargetFrom().delete(index)
  if (!source || sameModifierInput(source, next)) return
  const retarget = <B extends KeyboardBinding | DeviceBinding>(bound: B): B | undefined => {
    if (!bound.modifiers?.some((required) => sameModifierInput(required, source))) return undefined
    return { ...bound, modifiers: bound.modifiers.map((required) => (sameModifierInput(required, source) ? { ...next } : required)) }
  }
  forEachConfigBinding(props.config.core, retarget)
  forEachConfigBinding(props.config.modules, retarget)
}

// Bindings that required it (or the button it had before its device changed)
// no longer do.
function removeModifier(index: number) {
  const modifier = modifiers()[index]
  const sources = retargetFrom()
  const source = complete(modifier) ? modifier : sources.get(index)
  // The modifiers after it move up one place, their pending sources with them.
  const shifted = [...sources].filter(([position]) => position !== index)
  sources.clear()
  for (const [position, pending] of shifted) sources.set(position > index ? position - 1 : position, pending)
  const remaining = modifiers().filter((_, position) => position !== index)
  if (remaining.length > 0) props.config.core.modifiers = remaining
  else delete props.config.core.modifiers
  if (source && !remaining.some((other) => sameModifierInput(other, source))) removeDeclaredModifier(props.config, source)
}
</script>

<template>
  <section id="binding-modifiers" class="mt-5 scroll-mt-4 border-t pt-4" style="border-color: var(--app-border)">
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
