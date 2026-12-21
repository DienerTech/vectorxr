<script setup lang="ts">
import { computed, onMounted, onUnmounted, ref } from 'vue'
import GuideLink from '../GuideLink.vue'

import { t, type MessageKey } from '../../i18n/index.ts'
import { loadRuntimeStatus, type RuntimeStatusSession } from '../../lib/commands'
import DefaultProfileExclusions from '../DefaultProfileExclusions.vue'
import I18nText from '../I18nText.vue'
import ImageSettingsFields from '../ImageSettingsFields.vue'
import ProfileShell from '../ProfileShell.vue'
import SetupGuide from '../SetupGuide.vue'
import { imageSessionStatus, sharpeningNotices } from '../../lib/imageStatus'
import { imageNeutral, imageSettingsNeutral, type ImageSettings, type RegisteredApplication, type VectorXRConfig } from '../../lib/model'

const props = defineProps<{
  config: VectorXRConfig
  applications: RegisteredApplication[]
}>()

defineEmits<{
  addImageProfile: []
  removeImageProfile: [index: number]
  syncImageProfileName: [index: number]
}>()

const image = computed(() => props.config.modules.image)
const notes: Array<{ label: MessageKey; body: MessageKey }> = [
  { label: 'image.notes.support.label', body: 'image.notes.support.body' },
  { label: 'image.notes.cost.label', body: 'image.notes.cost.body' },
  { label: 'image.notes.framegen.label', body: 'image.notes.framegen.body' },
  { label: 'image.notes.osd.label', body: 'image.notes.osd.body' },
  { label: 'image.notes.screenshots.label', body: 'image.notes.screenshots.body' },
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
  const status = imageSessionStatus(session.state)
  const label = t(status.label)
  return { label: status.reason ? t('image.session.withReason', { status: label, reason: status.reason }) : label, chip: status.chip }
}

// Running games in which sharpening is asked for and cannot be applied, said
// beside every Sharpness slider with the layer's reason.
const sharpeningUnavailable = computed(() => sharpeningNotices(sessions.value).map((notice) => notice.reason
  ? t('image.fields.sharpeningUnavailable', { application: notice.application, reason: notice.reason })
  : t('image.fields.sharpeningUnavailableNoReason', { application: notice.application })))

const profileWarnings = computed(() => {
  const warnings = new Map<number, string[]>()
  const firstProfileByApplication = new Map<string, number>()
  const applicationNameById = new Map(props.applications.map((application) => [application.id, application.name]))

  image.value.profiles.forEach((profile, index) => {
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
        t('image.customProfiles.duplicateApplication', { application: appName, profile: firstIndex + 1 }),
      ])
    }
  })

  return warnings
})

function settingsSummary(settings: ImageSettings) {
  if (imageSettingsNeutral(settings)) return t('image.summary.none')
  const sharpening = settings.sharpness > 0
  const color = imageSettingsNeutral({ ...settings, sharpness: imageNeutral.sharpness }) === false
  if (sharpening && color) return t('image.summary.both', { value: settings.sharpness })
  return sharpening ? t('image.summary.sharpening', { value: settings.sharpness }) : t('image.summary.color')
}
</script>

<template>
  <div class="space-y-4">
    <article class="rounded-[1.25rem] border p-5 shadow-panel backdrop-blur surface-panel">
      <div class="mb-4">
        <h2 class="text-2xl font-semibold tracking-tight">{{ t('image.title') }}</h2>
        <p class="mt-2 max-w-3xl text-sm leading-6 text-muted">
          {{ t('image.intro') }}
        </p>
        <GuideLink guide="image" class="mt-2" />
        <p class="mt-1 max-w-3xl text-xs leading-5 text-muted" role="note">
          {{ t('image.liveNote') }}
        </p>
      </div>

      <SetupGuide class="mb-3" :title="t('image.notes.title')" :summary="t('image.notes.summary')">
        <ul class="list-disc space-y-1 pl-5 text-sm leading-6">
          <I18nText v-for="note in notes" :key="note.body" :keypath="note.body" tag="li">
            <template #label><strong>{{ t(note.label) }}</strong></template>
          </I18nText>
        </ul>
      </SetupGuide>

      <div class="mb-4 flex flex-wrap items-center gap-2 rounded-[1rem] border p-4 surface-panel-soft">
        <p class="eyebrow mr-1 text-xs uppercase tracking-[0.18em]">{{ t('image.status.heading') }}</p>
        <span v-if="statusError" class="text-xs text-muted">{{ t('image.status.unavailable') }}</span>
        <span v-else-if="!sessions.length" class="chip-idle rounded-full px-2.5 py-1 text-xs">{{ t('image.status.noSession') }}</span>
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
          <span class="eyebrow text-xs font-semibold uppercase tracking-[0.24em]">{{ t('image.defaultProfile.heading') }}</span>
          <span class="text-xs text-muted">{{ t('image.defaultProfile.appliesTo') }}</span>
          <span v-if="image.enabled" class="ml-auto rounded-full px-2.5 py-1 text-xs font-semibold uppercase tracking-[0.14em] chip-accent">
            {{ settingsSummary(image.defaults) }}
          </span>
        </summary>
        <div class="mt-3 flex flex-wrap items-center gap-2">
          <label class="pill-toggle inline-flex items-center gap-3 rounded-full px-4 py-2 text-sm font-medium">
            <input v-model="image.enabled" class="h-4 w-4 accent-depthxr-copper" type="checkbox" />
            {{ image.enabled ? t('image.defaultProfile.toggleOn') : t('image.defaultProfile.toggleOff') }}
          </label>
          <DefaultProfileExclusions :applications="applications" :profiles="image.profiles" />
        </div>
        <p v-if="!image.enabled" class="mt-2 text-xs text-muted">
          {{ t('image.defaultProfile.offNote') }}
        </p>
        <ImageSettingsFields v-else class="mt-3" :settings="image.defaults" :sharpening-unavailable="sharpeningUnavailable" />
      </details>
    </article>

    <section class="space-y-3">
      <div class="sticky top-0 z-20 flex flex-wrap items-center justify-between gap-3 rounded-[1rem] border px-4 py-3 shadow-panel backdrop-blur surface-panel-strong">
        <div class="min-w-0 flex-1">
          <h2 class="text-lg font-semibold tracking-tight">{{ t('image.customProfiles.heading') }}</h2>
          <p class="text-sm text-muted">{{ t('image.customProfiles.description') }}</p>
        </div>
        <button
          class="button-accent rounded-[0.75rem] px-5 py-2.5 text-sm font-medium"
          type="button"
          @click="$emit('addImageProfile')"
        >
          {{ t('image.customProfiles.add') }}
        </button>
      </div>

      <ProfileShell
        v-for="(profile, index) in image.profiles"
        :key="`image-profile-${index}`"
        :index="index"
        :profile="profile"
        :applications="applications"
        :module-label="t('image.title')"
        :warnings="profileWarnings.get(index)"
        @remove="$emit('removeImageProfile', index)"
        @sync-name="$emit('syncImageProfileName', index)"
      >
        <template #badges>
          <span v-if="profile.enabled" class="rounded-full px-3 py-1 text-xs font-semibold uppercase tracking-[0.16em] chip-accent">{{ settingsSummary(profile.settings) }}</span>
        </template>

        <ImageSettingsFields :settings="profile.settings" :sharpening-unavailable="sharpeningUnavailable" />
      </ProfileShell>

      <div
        v-if="image.profiles.length === 0"
        class="rounded-[1rem] border border-dashed px-6 py-7 text-center text-sm surface-panel-soft"
      >
        {{ t('image.customProfiles.empty') }}
      </div>
    </section>
  </div>
</template>
