<script setup lang="ts">
// Sharpening & Color: each eye's image is processed on its way to the headset.
import { computed } from 'vue'

import { t } from '../../i18n/index.ts'
import WalkthroughShot from './WalkthroughShot.vue'
import { fit, lerp, progress, type SceneProps } from './kit'

const props = defineProps<SceneProps>()

// Step 1: frames travel game -> VectorXR -> headset.
const flow = computed(() => ((props.time / (props.spb * 2)) % 1))
// Step 2: the sharpened half wipes across the picture on beats 2 to 8.
const wipe = computed(() => progress(props, 1, 2, 8))
// Step 3: the sliders move one after another; the picture follows them.
const brightness = computed(() => lerp(50, 62, progress(props, 2, 1, 3)))
const contrast = computed(() => lerp(50, 64, progress(props, 2, 4, 6)))
const saturation = computed(() => lerp(50, 70, progress(props, 2, 7, 9)))
const filter = computed(() => (props.step === 2 ? `brightness(${0.75 + brightness.value / 200}) contrast(${0.6 + contrast.value / 125}) saturate(${saturation.value / 50})` : 'none'))
const sliders = computed(() => [
  { label: t('image.fields.brightness.label'), value: brightness.value },
  { label: t('image.fields.contrast.label'), value: contrast.value },
  { label: t('image.fields.saturation.label'), value: saturation.value },
])
</script>

<template>
  <WalkthroughShot v-if="step === 3" guide="image" :beat="beat" :caption="caption" />
  <div v-else class="wt-stage">
    <svg viewBox="0 0 640 270" role="img" :aria-label="caption">
      <defs>
        <clipPath id="wt-img-pic"><rect x="40" y="30" width="330" height="200" rx="14" /></clipPath>
        <clipPath id="wt-img-sharp"><rect x="40" y="30" :width="330 * wipe" height="200" /></clipPath>
        <filter id="wt-img-soft"><feGaussianBlur stdDeviation="2.2" /></filter>
      </defs>

      <!-- step 1: the path -->
      <g class="wt-fade" :class="{ 'wt-hidden': step !== 0 }">
        <rect x="20" y="105" width="140" height="60" rx="12" class="wt-box" />
        <text x="90" y="140" text-anchor="middle" class="wt-label" :textLength="fit(t('guides.diagram.game'), 124, 14)" lengthAdjust="spacingAndGlyphs">{{ t('guides.diagram.game') }}</text>
        <rect x="250" y="100" width="150" height="70" rx="12" class="wt-accent" />
        <text x="325" y="140" text-anchor="middle" class="wt-label wt-strong" :textLength="fit(t('guides.diagram.layer'), 134, 14)" lengthAdjust="spacingAndGlyphs">{{ t('guides.diagram.layer') }}</text>
        <rect x="490" y="105" width="130" height="60" rx="12" class="wt-box" />
        <text x="555" y="140" text-anchor="middle" class="wt-label" :textLength="fit(t('guides.diagram.headset'), 114, 14)" lengthAdjust="spacingAndGlyphs">{{ t('guides.diagram.headset') }}</text>
        <path d="M 164 135 H 246 M 404 135 H 486" class="wt-track" />
        <circle :cx="164 + 82 * flow" cy="135" r="6" class="wt-frame" />
        <circle :cx="404 + 82 * flow" cy="135" r="6" class="wt-dot-accent" />
      </g>

      <!-- steps 2 and 3: the picture -->
      <g v-if="step >= 1" clip-path="url(#wt-img-pic)" :style="{ filter }">
        <g filter="url(#wt-img-soft)">
          <rect x="40" y="30" width="330" height="200" class="wt-img-sky" />
          <path d="M 40 200 L 130 110 L 190 160 L 260 90 L 370 200 Z" class="wt-img-hill" />
          <circle cx="305" cy="70" r="20" class="wt-img-sun" />
          <path d="M 70 230 L 90 175 L 110 230 Z M 300 230 L 320 170 L 340 230 Z" class="wt-img-tree" />
        </g>
        <g clip-path="url(#wt-img-sharp)">
          <rect x="40" y="30" width="330" height="200" class="wt-img-sky" />
          <path d="M 40 200 L 130 110 L 190 160 L 260 90 L 370 200 Z" class="wt-img-hill" />
          <circle cx="305" cy="70" r="20" class="wt-img-sun" />
          <path d="M 70 230 L 90 175 L 110 230 Z M 300 230 L 320 170 L 340 230 Z" class="wt-img-tree" />
        </g>
      </g>
      <rect v-if="step >= 1" x="40" y="30" width="330" height="200" rx="14" fill="none" class="wt-line" />
      <path v-if="step === 1 && wipe > 0 && wipe < 1" :d="`M ${40 + 330 * wipe} 30 V 230`" class="wt-line-accent" />

      <!-- step 2: labels -->
      <g class="wt-fade" :class="{ 'wt-hidden': step !== 1 }">
        <text x="400" y="100" class="wt-label wt-strong" :textLength="fit(t('image.fields.sharpness.label'), 220, 14)" lengthAdjust="spacingAndGlyphs">{{ t('image.fields.sharpness.label') }}</text>
        <text x="400" y="130" class="wt-small">{{ t('guides.diagram.before') }} → {{ t('guides.diagram.after') }}</text>
      </g>
      <!-- step 3: sliders -->
      <g class="wt-fade" :class="{ 'wt-hidden': step !== 2 }">
        <g v-for="(s, k) in sliders" :key="k" :transform="`translate(400, ${60 + k * 56})`">
          <text x="0" y="0" class="wt-small" :textLength="fit(s.label, 210, 13)" lengthAdjust="spacingAndGlyphs">{{ s.label }}</text>
          <rect x="0" y="12" width="200" height="6" rx="3" class="wt-soft" />
          <rect x="0" y="12" :width="2 * s.value" height="6" rx="3" class="wt-dot-accent" />
          <circle :cx="2 * s.value" cy="15" r="8" class="wt-knob" stroke="currentColor" />
        </g>
      </g>
    </svg>
  </div>
</template>

<style scoped>
.wt-img-sky {
  fill: #7fa7c9;
}
.wt-img-hill {
  fill: #4f7a52;
}
.wt-img-sun {
  fill: #f2c46b;
}
.wt-img-tree {
  fill: #2f4f35;
}
</style>
