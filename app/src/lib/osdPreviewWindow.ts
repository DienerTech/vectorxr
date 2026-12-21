import { onUnmounted, ref, watch, type Ref } from 'vue'
import { isTauri } from '@tauri-apps/api/core'
import { WebviewWindow } from '@tauri-apps/api/webviewWindow'
import { osdLayout, type OsdSettings } from './model'
import { t, type AppLocale } from '../i18n/index.ts'

export function useOsdPreviewWindow(settings: Ref<OsdSettings>, compact: Ref<boolean>, legible: Ref<boolean>, pivotSnapLine: Readonly<Ref<boolean>>, diagnostics: Readonly<Ref<string>>, locale: Readonly<Ref<AppLocale>>) {
  const opened = ref(false)
  const error = ref('')
  const channelId = `osd-preview-${crypto.randomUUID()}`
  const channel = new BroadcastChannel(channelId)
  let nativeWindow: WebviewWindow | null = null
  let browserWindow: Window | null = null
  let disposed = false
  const publish = () => channel.postMessage({ type: 'settings', settings: { ...osdLayout(settings.value), compact: compact.value }, legible: legible.value, pivotSnapLine: pivotSnapLine.value, diagnostics: diagnostics.value, locale: locale.value, theme: document.documentElement.dataset.theme, style: document.documentElement.dataset.style })
  channel.onmessage = ({ data }) => {
    if (data?.type === 'ready') publish()
    if (data?.type === 'view' && typeof data.legible === 'boolean') legible.value = data.legible
    if (data?.type === 'view' && typeof data.compact === 'boolean') compact.value = data.compact
    if (data?.type === 'closed') { opened.value = false; nativeWindow = null; browserWindow = null }
    if (data?.type === 'position' && Number.isFinite(data.horizontal) && Number.isFinite(data.vertical)) {
      settings.value.horizontalDegrees = Math.round(Math.max(-40, Math.min(40, data.horizontal)))
      settings.value.verticalDegrees = Math.round(Math.max(-35, Math.min(35, data.vertical)))
    }
  }
  watch([settings, compact, legible, pivotSnapLine, diagnostics, locale], publish, { deep: true })
  const themeObserver = new MutationObserver(publish)
  themeObserver.observe(document.documentElement, { attributes: true, attributeFilter: ['data-theme', 'data-style'] })
  function close() {
    void nativeWindow?.close().catch(() => {})
    browserWindow?.close()
  }
  async function open() {
    error.value = ''
    if (opened.value) {
      try { await nativeWindow?.setFocus(); browserWindow?.focus() } catch { opened.value = false }
      if (opened.value) return
    }
    const url = `/?osd-preview=${channelId}`
    opened.value = true
    if (isTauri()) {
      const preview = new WebviewWindow(channelId, { url, title: t('osd.previewWindow.windowTitle'), width: 760, height: 640, minWidth: 480, minHeight: 400, alwaysOnTop: true, dragDropEnabled: false })
      nativeWindow = preview
      await preview.once('tauri://created', () => { if (disposed) void preview.close() })
      await preview.once('tauri://error', () => { opened.value = false; nativeWindow = null; error.value = t('osd.previewWindow.openFailed') })
    } else {
      browserWindow = window.open(url, channelId, 'popup,width=760,height=640')
      if (!browserWindow) { opened.value = false; error.value = t('osd.previewWindow.popupBlocked') }
    }
  }
  window.addEventListener('beforeunload', close)
  onUnmounted(() => { disposed = true; close(); channel.close(); themeObserver.disconnect(); window.removeEventListener('beforeunload', close) })
  return { opened, error, open }
}
