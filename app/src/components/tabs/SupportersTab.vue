<script setup lang="ts">
import { computed, onMounted } from 'vue'

import { t } from '../../i18n/index.ts'
import { useCommunityStore } from '../../stores/communityStore'
import { displaySupporterTiers, type SupporterTierEmphasis, useSupportersStore } from '../../stores/supportersStore.ts'
import PatreonPromo from '../PatreonPromo.vue'

const supporters = useSupportersStore()
// The Patreon promotion's switch (community.json): while it is on, no
// published list means no one is credited yet, not that the Patreon is coming.
const community = useCommunityStore()
const patreonLive = computed(() => community.state.patreon !== null)
const tiers = computed(() => displaySupporterTiers(supporters.state.tiers))
const loading = computed(() => supporters.state.status === 'idle' || supporters.state.status === 'loading')
const emptyPublished = computed(() => !loading.value && supporters.state.status !== 'unavailable' && supporters.state.status !== 'unpublished' && !tiers.value.length)
const showThanks = computed(() => supporters.state.status !== 'unpublished' && !(emptyPublished.value && patreonLive.value))
const showPatreonPromo = computed(() => !loading.value && supporters.state.status !== 'unavailable')

const tierStyles: Record<SupporterTierEmphasis, { section: string; heading: string; list: string; name: string }> = {
  high: {
    section: 'supporter-tier-high mt-5 rounded-[1rem] px-5 py-4',
    heading: 'inline-flex items-center gap-2 accent-text text-xs font-bold uppercase tracking-[0.2em] [overflow-wrap:anywhere]',
    list: 'mt-3 grid gap-x-6 gap-y-3 sm:grid-cols-2',
    name: 'min-w-0 text-xl font-semibold leading-8 tracking-tight [overflow-wrap:anywhere]',
  },
  medium: {
    section: 'supporter-tier-medium mt-5 rounded-[0.95rem] px-4 py-4',
    heading: 'accent-text text-xs font-semibold uppercase tracking-[0.18em] [overflow-wrap:anywhere]',
    list: 'mt-3 grid gap-x-5 gap-y-2.5 sm:grid-cols-2 xl:grid-cols-3',
    name: 'min-w-0 text-lg font-semibold leading-7 tracking-tight [overflow-wrap:anywhere]',
  },
  base: {
    section: 'supporter-tier-base mt-5 pt-4',
    heading: 'text-muted text-xs font-semibold uppercase tracking-[0.16em] [overflow-wrap:anywhere]',
    list: 'mt-3 grid gap-x-5 gap-y-2 sm:grid-cols-2 xl:grid-cols-3',
    name: 'min-w-0 text-base font-medium leading-6 [overflow-wrap:anywhere]',
  },
}

onMounted(() => {
  void supporters.load()
  void community.load()
})
</script>

<template>
  <article class="rounded-[1.25rem] border p-5 shadow-panel backdrop-blur surface-panel" aria-labelledby="supporters-title">
    <div class="flex flex-wrap items-start justify-between gap-4">
      <div>
        <h2 id="supporters-title" class="text-2xl font-semibold tracking-tight">{{ t('app.tabs.supporters.label') }}</h2>
        <p v-if="showThanks" class="mt-2 max-w-3xl text-sm leading-6 text-muted">{{ t('app.supporters.thanks') }}</p>
      </div>
      <button
        class="button-secondary rounded-[0.75rem] px-3 py-1.5 text-sm font-medium"
        type="button"
        :disabled="loading"
        @click="supporters.load(true)"
      >{{ t('common.refresh') }}</button>
    </div>

    <div role="status" class="text-sm leading-6 text-muted">
      <p v-if="loading" class="mt-4">{{ t('common.loading') }}</p>
      <p v-else-if="supporters.state.status === 'unavailable'" class="mt-4">{{ t('app.supporters.unavailable') }}</p>
      <p v-else-if="supporters.state.status === 'unpublished'" class="mt-4">
        {{ patreonLive ? t('app.supporters.joinFirst') : t('app.supporters.comingSoon') }}
      </p>
      <p v-else-if="supporters.state.status === 'cached'" class="mt-4">{{ t('app.supporters.cached') }}</p>
      <p v-if="emptyPublished" class="mt-4">
        {{ patreonLive ? t('app.supporters.joinFirst') : t('app.supporters.empty') }}
      </p>
    </div>

    <section
      v-for="(tier, index) in tiers"
      :key="index"
      :data-supporter-emphasis="tier.emphasis"
      :class="tierStyles[tier.emphasis].section"
      :aria-labelledby="`supporter-tier-${index}`"
    >
      <h3 :id="`supporter-tier-${index}`" :class="tierStyles[tier.emphasis].heading">
        <span v-if="tier.emphasis === 'high'" class="supporter-tier-mark" aria-hidden="true" />
        <bdi>{{ tier.label }}</bdi>
      </h3>
      <ul :class="tierStyles[tier.emphasis].list" role="list">
        <li v-for="(name, position) in tier.names" :key="position" :class="tierStyles[tier.emphasis].name">
          <bdi>{{ name }}</bdi>
        </li>
      </ul>
    </section>

    <PatreonPromo
      v-if="showPatreonPromo"
      :class="tiers.length ? 'mt-6 border-t pt-4' : 'mt-2'"
      :style="tiers.length ? { borderColor: 'var(--app-border)' } : undefined"
    />
  </article>

  <section class="mt-5 rounded-[1.25rem] border p-5 shadow-panel backdrop-blur surface-panel" aria-labelledby="community-thanks-title">
    <h2 id="community-thanks-title" class="text-xl font-semibold tracking-tight">{{ t('app.supporters.communityTitle') }}</h2>
    <div class="mt-2 max-w-3xl space-y-2 text-sm leading-6 text-muted">
      <p>{{ t('app.supporters.communityThanks') }}</p>
      <p>{{ t('app.supporters.forumsThanks') }}</p>
    </div>
  </section>
</template>
