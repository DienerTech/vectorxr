<script setup lang="ts">
// Performance Crop: trim the edges of each eye's view, render fewer pixels.
import { computed } from 'vue'

import { t } from '../../i18n/index.ts'
import WalkthroughShot from './WalkthroughShot.vue'
import { fit, lerp, progress, type SceneProps } from './kit'

const props = defineProps<SceneProps>()

// Two eyes (x 40..300 and 340..600, y 30..200). The edges close in during step 2:
// top on beats 2-4, bottom on 4-6, the outer edges on 6-8. The shares match the
// guide's example: 8 % top, 15 % bottom, 10 % outer, about 69 % of the pixels.
const W = 260
const H = 170
const top = computed(() => 0.08 * H * progress(props, 1, 2, 4))
const bottom = computed(() => 0.15 * H * progress(props, 1, 4, 6))
const outer = computed(() => 0.1 * W * progress(props, 1, 6, 8))
const pixels = computed(() => lerp(100, 69, progress(props, 2, 2, 7)))
const eyes = [
  { x: 40, outerLeft: true, label: 'guides.diagram.leftEye' as const },
  { x: 340, outerLeft: false, label: 'guides.diagram.rightEye' as const },
]
</script>

<template>
  <WalkthroughShot v-if="step === 3" guide="crop" :beat="beat" :caption="caption" />
  <div v-else class="wt-stage">
    <svg viewBox="0 0 640 270" role="img" :aria-label="caption">
      <defs>
        <radialGradient id="wt-crop-look" cx="50%" cy="48%" r="55%">
          <stop offset="0%" style="stop-color: var(--app-accent); stop-opacity: 0.45" />
          <stop offset="60%" style="stop-color: var(--app-accent); stop-opacity: 0.08" />
          <stop offset="100%" style="stop-color: var(--app-accent); stop-opacity: 0" />
        </radialGradient>
      </defs>
      <g v-for="eye in eyes" :key="eye.x">
        <rect :x="eye.x" y="30" :width="W" :height="H" rx="14" class="wt-box" />
        <rect :x="eye.x" y="30" :width="W" :height="H" rx="14" fill="url(#wt-crop-look)" />
        <!-- the cropped edges -->
        <rect :x="eye.x" y="30" :width="W" :height="top" class="wt-band" />
        <rect :x="eye.x" :y="30 + H - bottom" :width="W" :height="bottom" class="wt-band" />
        <rect :x="eye.outerLeft ? eye.x : eye.x + W - outer" y="30" :width="outer" :height="H" class="wt-band" />
        <text :x="eye.x + W / 2" y="222" text-anchor="middle" class="wt-small">{{ t(eye.label) }}</text>
      </g>
      <!-- step 1: where you look, and the edges you rarely do -->
      <g class="wt-fade" :class="{ 'wt-hidden': step !== 0 }">
        <text x="320" y="252" text-anchor="middle" class="wt-small" :textLength="fit(t('guides.walkthrough.labels.rarelyLook'), 600, 13)" lengthAdjust="spacingAndGlyphs">{{ t('guides.walkthrough.labels.rarelyLook') }}</text>
      </g>
      <!-- step 2: cropped -->
      <g class="wt-fade" :class="{ 'wt-hidden': step !== 1 || beat < 2 }">
        <rect x="200" y="240" width="14" height="12" rx="3" class="wt-band" />
        <text x="220" y="251" class="wt-small" :textLength="fit(t('guides.diagram.cropped'), 200, 13)" lengthAdjust="spacingAndGlyphs">{{ t('guides.diagram.cropped') }}</text>
      </g>
      <!-- step 3: pixels -->
      <g class="wt-fade" :class="{ 'wt-hidden': step !== 2 }">
        <rect x="170" y="88" width="300" height="74" rx="14" class="wt-box" />
        <text x="190" y="116" class="wt-small" :textLength="fit(t('guides.walkthrough.labels.pixelsDrawn'), 170, 13)" lengthAdjust="spacingAndGlyphs">{{ t('guides.walkthrough.labels.pixelsDrawn') }}</text>
        <rect x="190" y="128" width="170" height="16" rx="5" class="wt-soft" />
        <rect x="190" y="128" :width="1.7 * pixels" height="16" rx="5" class="wt-accent" />
        <text x="452" y="146" text-anchor="end" class="wt-big">{{ Math.round(pixels) }}%</text>
      </g>
    </svg>
  </div>
</template>
