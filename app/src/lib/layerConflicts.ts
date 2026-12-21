import type { OpenXrLayerEntry, OpenXrLayerRegistrySlice, OpenXrLayerSnapshot } from './commands'
import type { ModuleId, VectorXRConfig } from './model'

export type OpenXrLayerConflictKind =
  | 'ofxrBridge'
  | 'toolkitTurbo'
  | 'toolkitQuad'
  | 'toolkitFrameGen'
  | 'quadviewsDuplicate'
  | 'quadviewsOrder'
  | 'cheeky'
  | 'fovCrop'

export type OpenXrLayerConflictSeverity = 'high' | 'warn'

export interface OpenXrLayerConflict {
  id: string
  kind: OpenXrLayerConflictKind
  severity: OpenXrLayerConflictSeverity
  layerName: string
  sliceId: string
  sliceLabel: string
}

export function isOfxrLayer(layer: Pick<OpenXrLayerEntry, 'layerName'>): boolean {
  const name = layer.layerName.toLowerCase()
  return name.startsWith('xr_apilayer_xrframebridge') || name.startsWith('xr_apilayer_ofxr')
}

export function isOpenXrToolkitLayer(layer: Pick<OpenXrLayerEntry, 'layerName'>): boolean {
  return layer.layerName.toLowerCase().includes('mbucchia_toolkit')
}

export function isQuadViewsFoveatedLayer(layer: Pick<OpenXrLayerEntry, 'layerName'>): boolean {
  return layer.layerName.toLowerCase().includes('quad_views_foveated')
}

export function isCheekyLayer(layer: Pick<OpenXrLayerEntry, 'layerName'>): boolean {
  return layer.layerName.toLowerCase() === 'xr_apilayer_cheeky_foveated_dlss'
}

export function isFovCropLayer(layer: Pick<OpenXrLayerEntry, 'layerName'>): boolean {
  return layer.layerName.toLowerCase() === 'xr_apilayer_mledour_fov_crop'
}

function moduleInUse(config: VectorXRConfig, moduleId: ModuleId): boolean {
  const mod = config.modules[moduleId]
  return mod.enabled || mod.profiles.some((profile) => profile.enabled)
}

function activeVectorXrInSlice(slice: OpenXrLayerRegistrySlice): OpenXrLayerEntry | undefined {
  return slice.layers.find((layer) => layer.isVectorXr && layer.enabled && layer.manifestExists)
    ?? slice.layers.find((layer) => layer.isVectorXr && layer.enabled)
}

// Detects enabled third-party OpenXR implicit API layers that are known to
// conflict with VectorXR (or with currently active VectorXR features / order).
export function detectOpenXrLayerConflicts(
  snapshot: OpenXrLayerSnapshot | null,
  config: VectorXRConfig,
): OpenXrLayerConflict[] {
  if (!snapshot) return []

  const anyVectorXrEnabled = snapshot.slices.some((slice) => activeVectorXrInSlice(slice) !== undefined)
  if (!anyVectorXrEnabled) return []

  const turboInUse = moduleInUse(config, 'turbo')
  const quadviewsInUse = moduleInUse(config, 'quadviews')
  const frameGenInUse = moduleInUse(config, 'framegen')
  const cropInUse = moduleInUse(config, 'crop')

  const conflicts: OpenXrLayerConflict[] = []
  const seen = new Set<string>()
  const push = (conflict: OpenXrLayerConflict) => {
    if (!seen.has(conflict.id)) {
      seen.add(conflict.id)
      conflicts.push(conflict)
    }
  }

  for (const slice of snapshot.slices) {
    const vector = activeVectorXrInSlice(slice)
    for (const layer of slice.layers) {
      if (!layer.enabled || layer.isVectorXr) continue
      if (isOfxrLayer(layer)) {
        push({
          id: `ofxr:${slice.id}:${layer.layerName.toLowerCase()}`,
          kind: 'ofxrBridge',
          severity: 'high',
          layerName: layer.layerName,
          sliceId: slice.id,
          sliceLabel: slice.label,
        })
      } else if (isOpenXrToolkitLayer(layer)) {
        if (turboInUse) {
          push({
            id: `oxrtk-turbo:${slice.id}`,
            kind: 'toolkitTurbo',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
        if (quadviewsInUse && vector && layer.order < vector.order) {
          push({
            id: `oxrtk-quad:${slice.id}`,
            kind: 'toolkitQuad',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
        if (frameGenInUse && vector && layer.order > vector.order) {
          push({
            id: `oxrtk-fg:${slice.id}`,
            kind: 'toolkitFrameGen',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
      } else if (isCheekyLayer(layer)) {
        if (frameGenInUse || quadviewsInUse) {
          push({
            id: `cheeky:${slice.id}`,
            kind: 'cheeky',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
      } else if (isQuadViewsFoveatedLayer(layer)) {
        if (quadviewsInUse) {
          push({
            id: `qvf-dup:${slice.id}`,
            kind: 'quadviewsDuplicate',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
        if (vector && vector.order < layer.order) {
          push({
            id: `qvf-order:${slice.id}`,
            kind: 'quadviewsOrder',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
      } else if (isFovCropLayer(layer)) {
        if (cropInUse) {
          push({
            id: `fov-crop:${slice.id}`,
            kind: 'fovCrop',
            severity: 'warn',
            layerName: layer.layerName,
            sliceId: slice.id,
            sliceLabel: slice.label,
          })
        }
      }
    }
  }

  return conflicts
}

export function conflictsForLayer(
  layer: Pick<OpenXrLayerEntry, 'slice' | 'layerName'>,
  conflicts: OpenXrLayerConflict[],
): OpenXrLayerConflict[] {
  const lower = layer.layerName.toLowerCase()
  return conflicts.filter((c) => c.sliceId === layer.slice && c.layerName.toLowerCase() === lower)
}
