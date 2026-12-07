<script setup lang="ts">
import { computed, nextTick, ref } from 'vue'

import DeviceBindingEditor from './DeviceBindingEditor.vue'
import { t } from '../i18n/index.ts'
import { pickSoundFile, playTestSound } from '../lib/commands'
import { errorText } from '../lib/errors'
import { bindingRequiresModifier, defaultDeviceBinding, defaultKeyboardBinding, defaultNoneBinding, defaultSoundFeedback, isDeclaredModifier, keyboardBindingKeyGroups, keyboardModifierKeys, modifierLabel, preserveBindingSound, withBindingModifier, defaultDoublePressMs, defaultLongPressMs, withPressKind, type InputBinding, type InputModifier, type PressKind, type SoundFeedback } from '../lib/model'
import { useConfigStore } from '../stores/configStore'

const props = defineProps<{
  modelValue: InputBinding
  label: string
  description: string
  noneText?: string
  // 'single' hides the deactivate sound row for momentary actions (e.g. set
  // origin) that only ever fire an activate cue.
  soundMode?: 'transition' | 'single'
  // Bundled default WAVs used when a sound path is empty; let actions with
  // their own cues (origin set/release, turbo on/off) test the right default.
  defaultActivateSound?: string
  defaultDeactivateSound?: string
  removable?: boolean
}>()

const emit = defineEmits<{
  'update:modelValue': [value: InputBinding]
  remove: []
}>()

type SoundPath = 'activateSound' | 'deactivateSound'

// The device buttons declared modifiers (Settings > Core): a binding can
// require some of them held; a binding on one never acts.
const store = useConfigStore()
const declaredModifiers = computed<InputModifier[]>(() => store.state.config.core.modifiers ?? [])
const boundToModifier = computed(() => isDeclaredModifier(props.modelValue, declaredModifiers.value))

// Settings > Core holds the declared modifiers: open it at their section.
async function openModifierSettings() {
  store.setActiveTab('core')
  await nextTick()
  document.getElementById('binding-modifiers')?.scrollIntoView({ block: 'start' })
}

function toggleRequiredModifier(modifier: InputModifier, enabled: boolean) {
  if (props.modelValue.type === 'none') {
    return
  }

  emit('update:modelValue', withBindingModifier(props.modelValue, modifier, enabled))
}

// Normal, long or double press: B and B long are two bindings (Settings >
// Core sets the durations).
const pressKind = computed({
  get: () => (props.modelValue.type === 'none' ? '' : props.modelValue.pressKind ?? ''),
  set: (kind: PressKind | '') => {
    if (props.modelValue.type === 'none') {
      return
    }

    emit('update:modelValue', withPressKind(props.modelValue, kind || undefined))
  },
})

const pressKindHint = computed(() => {
  if (props.modelValue.type === 'none' || !props.modelValue.pressKind) return ''
  const core = store.state.config.core
  return props.modelValue.pressKind === 'long'
    ? t('bindings.pressKind.longHint', { ms: core.longPressMs ?? defaultLongPressMs })
    : t('bindings.pressKind.doubleHint', { ms: core.doublePressMs ?? defaultDoublePressMs })
})

const soundError = ref('')

const sound = computed<SoundFeedback | null>(() => (props.modelValue.type === 'none' ? null : props.modelValue.sound ?? null))

const soundEnabled = computed({
  get: () => sound.value?.enabled ?? false,
  set: (enabled: boolean) => updateSound({ enabled }),
})

function updateSound(patch: Partial<SoundFeedback>) {
  if (props.modelValue.type === 'none') {
    return
  }

  const next: SoundFeedback = { ...(props.modelValue.sound ?? defaultSoundFeedback()), ...patch }
  emit('update:modelValue', { ...props.modelValue, sound: next })
}

function soundFileName(path: string): string {
  const trimmed = path.trim()
  if (!trimmed) {
    return t('bindings.sound.defaultTone')
  }

  return trimmed.split(/[/\\]/).pop() || trimmed
}

async function browseSound(which: SoundPath) {
  soundError.value = ''
  try {
    const picked = await pickSoundFile()
    if (picked) {
      updateSound({ [which]: picked })
    }
  } catch (error) {
    soundError.value = errorText(error, t('bindings.sound.pickerFailed'))
  }
}

async function testSound(which: SoundPath) {
  soundError.value = ''
  try {
    const defaultName = which === 'activateSound' ? props.defaultActivateSound : props.defaultDeactivateSound
    await playTestSound(sound.value?.[which] ?? '', which === 'activateSound', 100, defaultName)
  } catch (error) {
    soundError.value = errorText(error, t('bindings.sound.playFailed'))
  }
}

const soundRows = computed(() =>
  props.soundMode === 'single'
    ? [{ key: 'activateSound' as const, label: t('bindings.sound.single') }]
    : [
        { key: 'activateSound' as const, label: t('bindings.sound.activate') },
        { key: 'deactivateSound' as const, label: t('bindings.sound.deactivate') },
      ],
)

const bindingType = computed({
  get: () => props.modelValue.type,
  set: (type: InputBinding['type']) => {
    if (type === 'none') {
      emit('update:modelValue', defaultNoneBinding())
      return
    }

    emit('update:modelValue', preserveBindingSound(props.modelValue, type === 'keyboard' ? defaultKeyboardBinding() : defaultDeviceBinding()))
  },
})

const selectedPrimaryKey = computed({
  get: () => (props.modelValue.type === 'keyboard' ? props.modelValue.chord.find((key) => !keyboardModifierKeys.includes(key as never)) ?? 'F8' : 'F8'),
  set: (key: string) => {
    if (props.modelValue.type !== 'keyboard') {
      return
    }

    const modifiers = props.modelValue.chord.filter((item) => keyboardModifierKeys.includes(item as never))
    emit('update:modelValue', preserveBindingSound(props.modelValue, { type: 'keyboard', chord: [...modifiers, key] }))
  },
})

function toggleModifier(modifier: string, enabled: boolean) {
  if (props.modelValue.type !== 'keyboard') {
    return
  }

  const primaryKey = selectedPrimaryKey.value
  const modifiers = props.modelValue.chord.filter((item) => keyboardModifierKeys.includes(item as never) && item !== modifier)
  if (enabled) {
    modifiers.push(modifier)
  }

  emit('update:modelValue', preserveBindingSound(props.modelValue, { type: 'keyboard', chord: [...modifiers, primaryKey] }))
}

</script>

<template>
  <div class="rounded-[1rem] border p-4 surface-panel-soft">
    <div class="flex items-start justify-between gap-3">
      <div>
        <p class="text-sm font-semibold tracking-tight">{{ label }}</p>
        <p class="mt-1 text-sm leading-6 text-muted">{{ description }}</p>
      </div>
      <button
        v-if="removable"
        class="button-secondary shrink-0 rounded-[0.7rem] px-3 py-1.5 text-xs font-medium"
        type="button"
        @click="$emit('remove')"
      >
        {{ t('common.remove') }}
      </button>
    </div>

    <div class="mt-4 grid gap-3 sm:grid-cols-[repeat(auto-fit,minmax(150px,180px))]">
      <slot name="controls" />

      <label class="block">
        <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.editor.type') }}</span>
        <select v-model="bindingType" class="app-input w-full rounded-[0.75rem] px-4 py-2.5">
          <option value="none">{{ t('bindings.editor.types.none') }}</option>
          <option value="keyboard">{{ t('bindings.editor.types.keyboard') }}</option>
          <option value="device">{{ t('bindings.editor.types.device') }}</option>
        </select>
      </label>

      <label v-if="modelValue.type !== 'none'" class="block">
        <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.pressKind.label') }}</span>
        <select v-model="pressKind" class="app-input w-full rounded-[0.75rem] px-4 py-2.5" :title="t('bindings.pressKind.hint')">
          <option value="">{{ t('bindings.pressKind.normal') }}</option>
          <option value="long">{{ t('bindings.pressKind.long') }}</option>
          <option value="double">{{ t('bindings.pressKind.double') }}</option>
        </select>
      </label>
    </div>

    <p v-if="pressKindHint" class="mt-2 text-xs leading-5 text-muted">{{ pressKindHint }}</p>

    <div v-if="modelValue.type === 'none'" class="mt-4 rounded-[0.75rem] border border-dashed px-4 py-3 text-sm surface-panel-strong">
      {{ noneText || t('bindings.editor.noneText') }}
    </div>

    <div v-else-if="modelValue.type === 'keyboard'" class="mt-4 flex flex-wrap items-start gap-3">
      <div class="min-w-[240px]">
        <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.editor.modifiers') }}</span>
        <div class="flex flex-wrap gap-2">
          <label v-for="modifier in keyboardModifierKeys" :key="modifier" class="button-secondary inline-flex items-center gap-2 rounded-[0.75rem] px-3 py-2 text-sm">
            <input
              class="h-4 w-4 accent-depthxr-copper"
              type="checkbox"
              :checked="modelValue.chord.includes(modifier)"
              @change="toggleModifier(modifier, ($event.target as HTMLInputElement).checked)"
            />
            {{ modifier }}
          </label>
        </div>
      </div>

      <label class="block w-full sm:w-[220px]">
        <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.editor.primaryKey') }}</span>
        <select v-model="selectedPrimaryKey" class="app-input w-full rounded-[0.75rem] px-4 py-2.5">
          <optgroup v-for="group in keyboardBindingKeyGroups" :key="group.label" :label="group.label">
            <option v-for="option in group.options" :key="option" :value="option">{{ option }}</option>
          </optgroup>
        </select>
      </label>
    </div>

    <DeviceBindingEditor v-else :model-value="modelValue" @update:model-value="$emit('update:modelValue', $event)" />

    <div v-if="modelValue.type !== 'none' && boundToModifier" class="mt-4 rounded-[0.9rem] border px-4 py-3 text-sm leading-6 chip-warning" style="border-color: var(--app-border)" role="note">
      <p class="font-medium">{{ t('bindings.modifiers.boundAloneTitle') }}</p>
      <p class="mt-1">{{ t('bindings.modifiers.boundAloneBody') }}</p>
    </div>

    <div v-if="modelValue.type !== 'none' && declaredModifiers.length > 0" class="mt-4 min-w-[240px]">
      <span class="mb-1.5 block text-sm font-medium">{{ t('bindings.modifiers.required') }}</span>
      <div class="flex flex-wrap gap-2">
        <label
          v-for="modifier in declaredModifiers"
          :key="`${modifier.deviceGuid}:${modifier.inputPath}`"
          class="button-secondary inline-flex items-center gap-2 rounded-[0.75rem] px-3 py-2 text-sm"
        >
          <input
            class="h-4 w-4 accent-depthxr-copper"
            type="checkbox"
            :checked="bindingRequiresModifier(modelValue, modifier)"
            @change="toggleRequiredModifier(modifier, ($event.target as HTMLInputElement).checked)"
          />
          {{ modifierLabel(modifier) }}
        </label>
      </div>
      <p class="mt-1.5 text-xs leading-5 text-muted">
        {{ t('bindings.modifiers.requiredHint') }}
        <button class="ml-1 font-medium underline underline-offset-2" type="button" @click="openModifierSettings">{{ t('bindings.modifiers.manage') }}</button>
      </p>
    </div>
    <p v-else-if="modelValue.type !== 'none'" class="mt-4 text-xs leading-5 text-muted">
      {{ t('bindings.modifiers.noneDeclaredHint') }}
      <button class="ml-1 font-medium underline underline-offset-2" type="button" @click="openModifierSettings">{{ t('bindings.modifiers.manage') }}</button>
    </p>

    <div v-if="modelValue.type !== 'none'" class="mt-4 border-t pt-4" style="border-color: var(--app-border)">
      <label class="flex items-start gap-2.5">
        <input v-model="soundEnabled" class="mt-0.5 h-4 w-4 accent-depthxr-copper" type="checkbox" />
        <span>
          <span class="block text-sm font-medium">{{ soundMode === 'single' ? t('bindings.sound.playOnFire') : t('bindings.sound.playOnTransition') }}</span>
          <span class="mt-0.5 block text-sm leading-6 text-muted">{{ t('bindings.sound.explanation') }}</span>
        </span>
      </label>

      <div v-if="soundEnabled" class="mt-3 space-y-2">
        <div
          v-for="row in soundRows"
          :key="row.key"
          class="flex flex-wrap items-center gap-2"
        >
          <span class="w-[88px] shrink-0 text-sm font-medium">{{ row.label }}</span>
          <span class="app-readonly-field min-w-0 flex-1 truncate rounded-[0.75rem] px-3 py-2 text-sm" :title="sound?.[row.key] || t('bindings.sound.defaultTone')">
            {{ soundFileName(sound?.[row.key] ?? '') }}
          </span>
          <button class="button-secondary rounded-[0.75rem] px-3 py-2 text-sm font-medium" type="button" @click="browseSound(row.key)">
            {{ t('bindings.sound.browse') }}
          </button>
          <button
            v-if="sound?.[row.key]"
            class="button-secondary rounded-[0.75rem] px-3 py-2 text-sm font-medium"
            type="button"
            @click="updateSound({ [row.key]: '' })"
          >
            {{ t('common.reset') }}
          </button>
          <button class="button-accent rounded-[0.75rem] px-3 py-2 text-sm font-medium" type="button" @click="testSound(row.key)">
            ▶ {{ t('bindings.sound.test') }}
          </button>
        </div>

        <p v-if="soundError" class="text-sm chip-warning">{{ soundError }}</p>
      </div>
    </div>
  </div>
</template>
