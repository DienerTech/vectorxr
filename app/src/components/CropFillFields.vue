<script setup lang="ts">
import { computed, onMounted, ref, watch } from 'vue'

import OptionCards from './OptionCards.vue'
import { t, type MessageKey } from '../i18n/index.ts'
import { pickCropFillImage } from '../lib/commands'
import { cropFillKeptRect, cropFillOpeningOutline, cropFillOutlineClipPath, cropFillPlaceholderSample, rasterizeCropFillEye } from '../lib/cropFill'
import { errorText } from '../lib/errors'
import { cropFillFits, cropFillLimits, cropFillStyles, normalizeCropFillTint, type CropFillFit, type CropFillLevel, type CropFillStyle, type CropSettings } from '../lib/model'

// Performance Crop's fill: the picture shown in the area the crop cut away.
// Part of the shared crop editor (the Default Profile and each custom
// profile); fields mutate the passed-in reactive `settings.fill` directly.
// Unlike the edges, these apply while the game runs: no restart mark.
const props = defineProps<{
  settings: CropSettings
}>()

const fill = computed(() => props.settings.fill)

const styleOptions = computed<{ value: CropFillStyle; label: string; description: string }[]>(() =>
  cropFillStyles.map((style) => ({
    value: style,
    label: t(`crop.fill.style.${style}.label` as MessageKey),
    description: t(`crop.fill.style.${style}.description` as MessageKey),
  })))

const fitOptions = computed<{ value: CropFillFit; label: string; description: string }[]>(() =>
  cropFillFits.map((fit) => ({
    value: fit,
    label: t(`crop.fill.fit.${fit}.label` as MessageKey),
    description: t(`crop.fill.fit.${fit}.description` as MessageKey),
  })))

// Corner rounding shapes the fill's opening, so it is shown with the fill off
// too, disabled and with the reason: with black borders there is nothing to
// round, and it does not turn a fill on by itself.
const levels: CropFillLevel[] = ['opacity', 'brightness', 'softness', 'rounding']
const levelLabel = (level: CropFillLevel) => t(`crop.fill.${level}.label` as MessageKey)
const levelHelp = (level: CropFillLevel) => t(`crop.fill.${level}.help` as MessageKey)

// The file always holds "#RRGGBB"; the colour input wants lower case.
const tintValid = computed(() => normalizeCropFillTint(fill.value.tint) !== null)
const tintForPicker = computed(() => (normalizeCropFillTint(fill.value.tint) ?? '#FFFFFF').toLowerCase())
function setTint(value: string) {
  const tint = normalizeCropFillTint(value)
  if (tint) fill.value.tint = tint
}

const imageError = ref('')
const imageName = computed(() => fill.value.imagePath.split(/[\\/]/).pop() ?? '')

async function chooseImage() {
  imageError.value = ''
  try {
    const picked = await pickCropFillImage(fill.value.imagePath)
    if (!picked) return
    if (!/\.png$/i.test(picked)) {
      imageError.value = t('crop.fill.image.notPng')
      return
    }
    fill.value.imagePath = picked
  } catch (error) {
    imageError.value = errorText(error, t('crop.fill.image.pickerFailed'))
  }
}

function clearImage() {
  imageError.value = ''
  fill.value.imagePath = ''
}

// The preview: each eye's whole image with the fill drawn as the layer draws
// it (lib/cropFill), and the kept rectangle laid over it as the game's image.
// The app does not read the user's PNG: a placeholder pattern stands in.
const previewSize = 176
const canvases = ref<HTMLCanvasElement[]>([])
const eyes = [
  { index: 0 as const, label: 'crop.fields.result.leftEye' as MessageKey },
  { index: 1 as const, label: 'crop.fields.result.rightEye' as MessageKey },
]

const keptStyles = computed(() => eyes.map(({ index }) => {
  const kept = cropFillKeptRect(props.settings, index)
  // With rounded corners the game's image shows through the rounded opening.
  const outline = cropFillOpeningOutline(fill.value, props.settings, index)
  return {
    left: `${(kept.left + 1) * 50}%`,
    top: `${(1 - kept.up) * 50}%`,
    width: `${(kept.right - kept.left) * 50}%`,
    height: `${(kept.up - kept.down) * 50}%`,
    ...(outline ? { clipPath: cropFillOutlineClipPath(outline) } : {}),
  }
}))

function draw() {
  const sample = fill.value.style === 'image' && fill.value.imagePath ? cropFillPlaceholderSample : undefined
  for (const { index } of eyes) {
    const context = canvases.value[index]?.getContext('2d')
    if (!context) continue
    const image = context.createImageData(previewSize, previewSize)
    image.data.set(rasterizeCropFillEye(fill.value, props.settings, index, previewSize, previewSize, sample))
    context.putImageData(image, 0, 0)
  }
}

onMounted(draw)
watch(
  () => [fill.value.enabled, fill.value.style, fill.value.tint, fill.value.opacity, fill.value.brightness, fill.value.softness,
    fill.value.rounding, fill.value.imagePath, props.settings.top, props.settings.bottom, props.settings.outer, props.settings.inner],
  draw,
  { flush: 'post' },
)
</script>

<template>
  <div class="space-y-3 rounded-[1rem] border p-4 surface-panel-soft" data-crop-fill>
    <div class="flex flex-wrap items-start justify-between gap-3">
      <div class="min-w-0 flex-1">
        <p class="eyebrow flex flex-wrap items-center gap-2 text-xs uppercase tracking-[0.18em]">
          {{ t('crop.fill.heading') }}
          <span class="chip-idle rounded-full px-2 py-0.5 text-[10px] font-semibold uppercase tracking-[0.14em]">{{ t('crop.fill.live') }}</span>
        </p>
        <p class="mt-1 max-w-3xl text-xs leading-5 text-muted">{{ t('crop.fill.intro') }}</p>
      </div>
      <label class="pill-toggle inline-flex cursor-pointer items-center gap-3 rounded-full px-4 py-2 text-sm font-medium">
        <input v-model="fill.enabled" class="h-4 w-4 accent-depthxr-copper" type="checkbox" />
        {{ fill.enabled ? t('crop.fill.toggleOn') : t('crop.fill.toggleOff') }}
      </label>
    </div>

    <template v-if="!fill.enabled">
      <p class="text-xs text-muted">{{ t('crop.fill.offNote') }}</p>
      <div class="max-w-xl" data-crop-fill-rounding-off>
        <span class="flex items-center gap-1.5 text-sm font-medium text-muted">{{ t('crop.fill.rounding.label') }}</span>
        <span class="mt-2 flex items-center gap-3 opacity-60">
          <input :value="fill.rounding" class="h-2 min-w-0 flex-1 accent-depthxr-copper" :aria-label="t('crop.fill.rounding.label')" type="range" :min="cropFillLimits.rounding.min" :max="cropFillLimits.rounding.max" step="1" disabled />
          <input :value="fill.rounding" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fill.valueLabel', { name: t('crop.fill.rounding.label') })" type="number" disabled />
        </span>
        <p class="mt-1 text-xs leading-5 text-muted">{{ t('crop.fill.rounding.needsFill') }}</p>
      </div>
    </template>
    <template v-else>
      <div class="grid gap-3 xl:grid-cols-3">
        <div class="space-y-4 xl:col-span-2">
          <OptionCards v-model="fill.style" :legend="t('crop.fill.style.legend')" :options="styleOptions" />

          <template v-if="fill.style === 'image'">
            <div class="rounded-[0.9rem] border p-3 surface-panel" style="border-color: var(--app-border)">
              <div class="flex flex-wrap items-start justify-between gap-3">
                <div class="min-w-0 flex-1">
                  <p class="text-sm font-semibold tracking-tight" style="color: var(--app-text)">{{ t('crop.fill.image.title') }}</p>
                  <p v-if="fill.imagePath" class="mt-1 break-all font-mono text-xs leading-5" style="color: var(--app-text)" data-crop-fill-image>{{ fill.imagePath }}</p>
                  <p v-else class="mt-1 text-xs leading-5 text-muted" data-crop-fill-image>{{ t('crop.fill.image.none') }}</p>
                  <p v-if="imageError" class="mt-1 text-xs leading-5" style="color: var(--app-danger-text)" role="alert">{{ imageError }}</p>
                </div>
                <div class="flex flex-wrap items-center gap-2">
                  <button class="button-secondary rounded-[0.75rem] px-3 py-2 text-sm font-medium" type="button" @click="chooseImage">
                    {{ t('crop.fill.image.choose') }}
                  </button>
                  <button class="button-secondary rounded-[0.75rem] px-3 py-2 text-sm font-medium" type="button" :disabled="!fill.imagePath" @click="clearImage">
                    {{ t('crop.fill.image.clear') }}
                  </button>
                </div>
              </div>
            </div>
            <OptionCards v-model="fill.imageFit" :legend="t('crop.fill.fit.legend')" :options="fitOptions" />
          </template>

          <div>
            <span class="flex items-center gap-1.5 text-sm font-medium">
              {{ t('crop.fill.tint.label') }}
              <span :title="t('crop.fill.tint.help')" class="cursor-help select-none text-xs text-muted">ⓘ</span>
            </span>
            <span class="mt-2 flex items-center gap-3">
              <input
                :value="tintForPicker"
                class="app-input manual-input-select h-9 w-16 shrink-0 cursor-pointer rounded-lg"
                type="color"
                :aria-label="t('crop.fill.tint.colorAria')"
                @input="setTint(($event.target as HTMLInputElement).value)"
              />
              <input
                :value="fill.tint"
                class="app-input w-[6.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 font-mono text-sm"
                :class="{ 'app-input-error': !tintValid }"
                maxlength="7"
                spellcheck="false"
                :aria-label="t('crop.fill.tint.hexAria')"
                @input="setTint(($event.target as HTMLInputElement).value)"
                @blur="($event.target as HTMLInputElement).value = fill.tint"
              />
              <span class="min-w-0 text-xs leading-5 text-muted">{{ t('crop.fill.tint.help') }}</span>
            </span>
          </div>

          <label v-for="level in levels" :key="level" class="block">
            <span class="flex items-center gap-1.5 text-sm font-medium">
              {{ levelLabel(level) }}
              <span :title="levelHelp(level)" class="cursor-help select-none text-xs text-muted">ⓘ</span>
            </span>
            <span class="mt-2 flex items-center gap-3">
              <input v-model.number="fill[level]" class="h-2 min-w-0 flex-1 cursor-pointer accent-depthxr-copper" :aria-label="levelLabel(level)" type="range" :min="cropFillLimits[level].min" :max="cropFillLimits[level].max" step="1" />
              <input v-model.number="fill[level]" class="app-input w-[4.5rem] shrink-0 rounded-[0.75rem] px-2 py-1.5 text-right text-sm" :aria-label="t('crop.fill.valueLabel', { name: levelLabel(level) })" type="number" :min="cropFillLimits[level].min" :max="cropFillLimits[level].max" step="1" />
            </span>
          </label>
        </div>

        <div>
          <p class="eyebrow text-xs uppercase tracking-[0.18em]">{{ t('crop.fill.preview.heading') }}</p>
          <div class="mt-3 grid max-w-[22rem] grid-cols-2 gap-2" role="img" :aria-label="t('crop.fill.preview.diagram')">
            <div
              v-for="eye in eyes"
              :key="eye.index"
              class="relative aspect-square overflow-hidden rounded-[0.5rem] border bg-black"
              style="border-color: var(--app-border-strong)"
              :title="t(eye.label)"
            >
              <canvas
                :ref="(element) => { if (element) canvases[eye.index] = element as HTMLCanvasElement }"
                class="block h-full w-full"
                :width="previewSize"
                :height="previewSize"
                aria-hidden="true"
              />
              <span
                class="absolute rounded-[0.2rem] border"
                :style="{ ...keptStyles[eye.index], background: 'var(--app-accent-soft)', borderColor: 'var(--app-accent)' }"
                aria-hidden="true"
              />
            </div>
          </div>
          <p v-if="fill.style === 'image'" class="mt-3 text-xs leading-5 text-muted" data-crop-fill-placeholder>
            {{ fill.imagePath ? t('crop.fill.preview.placeholder', { file: imageName }) : t('crop.fill.preview.noPicture') }}
          </p>
          <p class="mt-2 text-xs leading-5 text-muted">{{ t('crop.fill.preview.note') }}</p>
        </div>
      </div>

      <ul class="list-disc space-y-1 border-t pl-5 pt-3 text-xs leading-5 text-muted" style="border-color: var(--app-border)" role="note">
        <li>{{ t('crop.fill.notes.live') }}</li>
        <li>{{ t('crop.fill.notes.cropOnly') }}</li>
        <li>{{ t('crop.fill.notes.layer') }}</li>
      </ul>
    </template>
  </div>
</template>
