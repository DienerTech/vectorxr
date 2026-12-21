<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref } from 'vue'
import GuideLink from '../GuideLink.vue'

import { t, type MessageKey } from '../../i18n/index.ts'
import { loadRuntimeStatus, type RuntimeStatusSession } from '../../lib/commands'
import CropSettingsFields from '../CropSettingsFields.vue'
import DefaultProfileExclusions from '../DefaultProfileExclusions.vue'
import I18nText from '../I18nText.vue'
import ProfileShell from '../ProfileShell.vue'
import SetupGuide from '../SetupGuide.vue'
import { cropRetained, type CropSettings, type RegisteredApplication, type VectorXRConfig } from '../../lib/model'
import { cropFillWarnings, cropWarnings } from '../../lib/validation'

const props = defineProps<{
  config: VectorXRConfig
  applications: RegisteredApplication[]
}>()

defineEmits<{
  addCropProfile: []
  removeCropProfile: [index: number]
  syncCropProfileName: [index: number]
}>()

const crop = computed(() => props.config.modules.crop)
const restartNote = computed(() => t('crop.restartNote'))
const quadviewsWarnings = computed(() => [...cropWarnings(props.config), ...cropFillWarnings(props.config)])

const notes: Array<{ label: MessageKey; body: MessageKey }> = [
  { label: 'crop.notes.borders.label', body: 'crop.notes.borders.body' },
  { label: 'crop.notes.hud.label', body: 'crop.notes.hud.body' },
  { label: 'crop.notes.fps.label', body: 'crop.notes.fps.body' },
  { label: 'crop.notes.quadviews.label', body: 'crop.notes.quadviews.body' },
  { label: 'crop.notes.runtime.label', body: 'crop.notes.runtime.body' },
  { label: 'crop.notes.conflicts.label', body: 'crop.notes.conflicts.body' },
]

// Live session status relayed by the layer.
const sessions = ref<RuntimeStatusSession[]>([])
const statusError = ref(false)
let disposed = false
let poll: ReturnType<typeof setTimeout> | undefined
async function refresh() {
  try {
    const status = await loadRuntimeStatus()
    if (!disposed) { sessions.value = status.sessions; statusError.value = false }
  } catch { if (!disposed) statusError.value = true }
  if (!disposed) poll = setTimeout(refresh, 2000)
}
onMounted(refresh)
onUnmounted(() => { disposed = true; if (poll) clearTimeout(poll) })

// The layer's state, with its English reason shown as it reads.
function sessionStatus(session: RuntimeStatusSession): { label: string; chip: string } {
  const reason = session.state.cropReason?.trim()
  const withReason = (status: string) => reason ? t('crop.session.withReason', { status, reason }) : status
  // An empty state is a layer that does not report this feature, like an absent one.
  switch (session.state.cropState || undefined) {
    case 'active': return { label: withReason(t('crop.session.active')), chip: 'chip-success' }
    case 'full-size': return { label: withReason(t('crop.session.fullSize')), chip: 'chip-warning' }
    case 'pending': return { label: withReason(t('crop.session.pending')), chip: 'chip-idle' }
    case 'immutable': return { label: withReason(t('crop.session.immutable')), chip: 'chip-warning' }
    case 'no-query': return { label: withReason(t('crop.session.noQuery')), chip: 'chip-warning' }
    case 'quadviews': return { label: withReason(t('crop.session.quadviews')), chip: 'chip-idle' }
    case 'layer-conflict': return { label: withReason(t('crop.session.layerConflict')), chip: 'chip-warning' }
    case 'restart': return { label: withReason(t('crop.session.restart')), chip: 'chip-warning' }
    case 'not-stereo': return { label: withReason(t('crop.session.notStereo')), chip: 'chip-idle' }
    case 'off': return { label: withReason(t('crop.session.off')), chip: 'chip-idle' }
    case undefined: return { label: t('crop.session.needsLayer'), chip: 'chip-idle' }
    default: return { label: withReason(t('crop.session.unknown')), chip: 'chip-idle' }
  }
}

const profileWarnings = computed(() => {
  const warnings = new Map<number, string[]>()
  const firstProfileByApplication = new Map<string, number>()
  const applicationNameById = new Map(props.applications.map((application) => [application.id, application.name]))

  crop.value.profiles.forEach((profile, index) => {
    if (!profile.enabled) {
      return
    }

    for (const applicationId of profile.applicationIds) {
      const firstIndex = firstProfileByApplication.get(applicationId)
      if (firstIndex === undefined) {
        firstProfileByApplication.set(applicationId, index)
        continue
      }

      const appName = applicationNameById.get(applicationId) ?? applicationId
      warnings.set(index, [
        ...(warnings.get(index) ?? []),
        t('crop.customProfiles.duplicateApplication', { application: appName, profile: firstIndex + 1 }),
      ])
    }
  })

  return warnings
})

function settingsSummary(settings: CropSettings) {
  const retained = cropRetained(settings)
  if (retained.pixels >= 1) return t('crop.summary.none')
  return t('crop.summary.kept', { width: Math.round(retained.horizontal * 100), height: Math.round(retained.vertical * 100) })
}
</script>

<template>
  <div class="space-y-4">
    <article class="rounded-[1.25rem] border p-5 shadow-panel backdrop-blur surface-panel">
      <div class="mb-4">
        <h2 class="text-2xl font-semibold tracking-tight">{{ t('crop.title') }}</h2>
        <p class="mt-2 max-w-3xl text-sm leading-6 text-muted">
          {{ t('crop.intro') }}
        </p>
        <GuideLink guide="crop" class="mt-2" />
      </div>

      <div
        v-for="warning in quadviewsWarnings"
        :key="warning"
        class="mb-4 rounded-[0.9rem] border px-4 py-3 text-sm leading-6 chip-warning"
        style="border-color: var(--app-border)"
        role="note"
      >
        {{ warning }}
      </div>

      <SetupGuide class="mb-3" :title="t('crop.notes.title')" :summary="t('crop.notes.summary')">
        <ul class="list-disc space-y-1 pl-5 text-sm leading-6">
          <I18nText v-for="note in notes" :key="note.body" :keypath="note.body" tag="li">
            <template #label><strong>{{ t(note.label) }}</strong></template>
          </I18nText>
        </ul>
      </SetupGuide>

      <p class="mb-4 flex items-start gap-2 text-xs leading-5 text-muted" role="note">
        <span class="restart-required-mark" aria-hidden="true">&#8635;</span>
        <I18nText keypath="crop.restartToApply.body">
          <template #label><strong class="font-semibold">{{ t('crop.restartToApply.label') }}</strong></template>
        </I18nText>
      </p>

      <div class="mb-4 flex flex-wrap items-center gap-2 rounded-[1rem] border p-4 surface-panel-soft">
        <p class="eyebrow mr-1 text-xs uppercase tracking-[0.18em]">{{ t('crop.status.heading') }}</p>
        <span v-if="statusError" class="text-xs text-muted">{{ t('crop.status.unavailable') }}</span>
        <span v-else-if="!sessions.length" class="chip-idle rounded-full px-2.5 py-1 text-xs">{{ t('crop.status.noSession') }}</span>
        <template v-else>
          <span v-for="session in sessions" :key="session.sessionId" class="rounded-full px-2.5 py-1 text-xs" :class="sessionStatus(session).chip">
            <strong class="font-semibold">{{ session.application }}</strong> · {{ sessionStatus(session).label }}
          </span>
        </template>
      </div>

      <details class="section-disclosure border-t pt-4" style="border-color: var(--app-border)" open>
        <summary class="flex flex-wrap items-center gap-2">
          <svg aria-hidden="true" class="section-chevron h-3.5 w-3.5" viewBox="0 0 20 20" fill="currentColor">
            <path fill-rule="evenodd" d="M7.2 14.8a1 1 0 0 1 0-1.4L10.6 10 7.2 6.6a1 1 0 1 1 1.4-1.4l4.1 4.1a1 1 0 0 1 0 1.4l-4.1 4.1a1 1 0 0 1-1.4 0Z" clip-rule="evenodd" />
          </svg>
          <span class="eyebrow text-xs font-semibold uppercase tracking-[0.24em]">{{ t('crop.defaultProfile.heading') }}</span>
          <span class="text-xs text-muted">{{ t('crop.defaultProfile.appliesTo') }}</span>
          <span v-if="crop.enabled" class="ml-auto rounded-full px-2.5 py-1 text-xs font-semibold uppercase tracking-[0.14em] chip-accent">
            {{ settingsSummary(crop.defaults) }}
          </span>
        </summary>
        <div class="mt-3 flex flex-wrap items-center gap-2">
          <label class="pill-toggle inline-flex items-center gap-3 rounded-full px-4 py-2 text-sm font-medium" :title="restartNote">
            <input v-model="crop.enabled" class="h-4 w-4 accent-depthxr-copper" type="checkbox" />
            {{ crop.enabled ? t('crop.defaultProfile.toggleOn') : t('crop.defaultProfile.toggleOff') }}
            <span class="restart-required-mark" :title="restartNote">&#8635;</span>
          </label>
          <DefaultProfileExclusions :applications="applications" :profiles="crop.profiles" />
        </div>
        <p v-if="!crop.enabled" class="mt-2 text-xs text-muted">
          {{ t('crop.defaultProfile.offNote') }}
        </p>
        <template v-else>
          <I18nText keypath="crop.defaultProfile.onWarning.body" tag="div" class="mt-3 rounded-[0.9rem] border px-4 py-3 text-sm leading-6 chip-warning" style="border-color: var(--app-border)">
            <template #label><strong>{{ t('crop.defaultProfile.onWarning.label') }}</strong></template>
          </I18nText>
          <CropSettingsFields class="mt-3" :settings="crop.defaults" />
        </template>
      </details>
    </article>

    <section class="space-y-3">
      <div class="sticky top-0 z-20 flex flex-wrap items-center justify-between gap-3 rounded-[1rem] border px-4 py-3 shadow-panel backdrop-blur surface-panel-strong">
        <div class="min-w-0 flex-1">
          <h2 class="text-lg font-semibold tracking-tight">{{ t('crop.customProfiles.heading') }}</h2>
          <p class="text-sm text-muted">{{ t('crop.customProfiles.description') }}</p>
        </div>
        <button
          class="button-accent rounded-[0.75rem] px-5 py-2.5 text-sm font-medium"
          type="button"
          @click="$emit('addCropProfile')"
        >
          {{ t('crop.customProfiles.add') }}
        </button>
      </div>

      <ProfileShell
        v-for="(profile, index) in crop.profiles"
        :key="`crop-profile-${index}`"
        :index="index"
        :profile="profile"
        :applications="applications"
        :module-label="t('crop.title')"
        :enabled-change-note="restartNote"
        :warnings="profileWarnings.get(index)"
        @remove="$emit('removeCropProfile', index)"
        @sync-name="$emit('syncCropProfileName', index)"
      >
        <template #badges>
          <span v-if="profile.enabled" class="rounded-full px-3 py-1 text-xs font-semibold uppercase tracking-[0.16em] chip-accent">{{ settingsSummary(profile.settings) }}</span>
        </template>

        <CropSettingsFields :settings="profile.settings" />
      </ProfileShell>

      <div
        v-if="crop.profiles.length === 0"
        class="rounded-[1rem] border border-dashed px-6 py-7 text-center text-sm surface-panel-soft"
      >
        {{ t('crop.customProfiles.empty') }}
      </div>
    </section>
  </div>
</template>
