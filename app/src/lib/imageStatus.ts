// What a running game's session says about Sharpening & Color, as the page
// shows it: the status chip, and whether sharpening that is asked for cannot
// be applied there (noted beside the Sharpness slider).

export interface ImageSessionState {
  imageState?: string
  imageReason?: string
  imageSharpening?: string
}

// 'on' | 'off' | 'pending' | 'unavailable', or undefined when the layer does
// not say.
export type ImageSharpening = 'on' | 'off' | 'pending' | 'unavailable'

const sharpeningStates: readonly string[] = ['on', 'off', 'pending', 'unavailable']

// Older layers do not report it. Their one case of sharpening left
// out while the color applied is read from the state and the reason they
// gave: Frame Generation composing Quadviews' views itself.
const legacyNoQuadSharpening = /sharpening isn't applied/i

export function sessionSharpening(state: ImageSessionState): ImageSharpening | undefined {
  const reported = state.imageSharpening?.trim()
  if (reported) {
    return sharpeningStates.includes(reported) ? (reported as ImageSharpening) : undefined
  }
  if (state.imageState === 'framegen' && legacyNoQuadSharpening.test(state.imageReason ?? '')) {
    return 'unavailable'
  }
  return undefined
}

export type ImageSessionLabel =
  | 'image.session.active'
  | 'image.session.pending'
  | 'image.session.framegen'
  | 'image.session.framegenNoSharpening'
  | 'image.session.unsupported'
  | 'image.session.failed'
  | 'image.session.off'
  | 'image.session.needsLayer'
  | 'image.session.unknown'

export interface ImageSessionStatus {
  label: ImageSessionLabel
  chip: 'chip-success' | 'chip-idle' | 'chip-accent' | 'chip-warning'
  // The layer's English reason, shown as it reads; empty when it gave none
  // or does not report this feature.
  reason: string
}

export function imageSessionStatus(state: ImageSessionState): ImageSessionStatus {
  const reason = state.imageReason?.trim() ?? ''
  // An empty state is a layer that does not report this feature, like an absent one.
  switch (state.imageState || undefined) {
    case 'active': return { label: 'image.session.active', chip: 'chip-success', reason }
    case 'pending': return { label: 'image.session.pending', chip: 'chip-idle', reason }
    case 'framegen':
      return sessionSharpening(state) === 'unavailable'
        ? { label: 'image.session.framegenNoSharpening', chip: 'chip-warning', reason }
        : { label: 'image.session.framegen', chip: 'chip-accent', reason }
    case 'unsupported': return { label: 'image.session.unsupported', chip: 'chip-warning', reason }
    case 'failed': return { label: 'image.session.failed', chip: 'chip-warning', reason }
    case 'off': return { label: 'image.session.off', chip: 'chip-idle', reason }
    case undefined: return { label: 'image.session.needsLayer', chip: 'chip-idle', reason: '' }
    default: return { label: 'image.session.unknown', chip: 'chip-idle', reason }
  }
}

export interface SharpeningNotice {
  application: string
  reason: string
}

// The running games in which sharpening is asked for and cannot be applied,
// each with the layer's reason. One entry per application.
export function sharpeningNotices(sessions: ReadonlyArray<{ application: string; state: ImageSessionState }>): SharpeningNotice[] {
  const notices: SharpeningNotice[] = []
  for (const session of sessions) {
    if (sessionSharpening(session.state) !== 'unavailable') continue
    if (notices.some((notice) => notice.application === session.application)) continue
    notices.push({ application: session.application, reason: session.state.imageReason?.trim() ?? '' })
  }
  return notices
}
