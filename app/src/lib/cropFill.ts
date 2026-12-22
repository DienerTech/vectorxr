import type { CropFillSettings, CropSettings } from './model'

// The picture Performance Crop's fill shows, as the layer draws it
// (layer/src/crop_fill.cpp), for the app's preview. Keep the formulas and the
// constants the same as the layer's. Only types are imported, so node:test can
// load this module directly.
//
// The preview assumes a generic headset: each eye's image spans -1..1 in
// tangent space both ways (x to the right, y up) and the eyes are not canted.

// The longest fade from the game's edge (softness 100), in tangent units.
export const cropFillMaxFadeDistance = 0.35

export interface CropFillRect {
  left: number
  right: number
  down: number
  up: number
}

export interface CropFillColor {
  red: number
  green: number
  blue: number
}

// A direction from the head: azimuth to the right and elevation up, radians.
export interface CropFillDirection {
  azimuth: number
  elevation: number
}

// The user's picture over black at a direction, before the tint.
export type CropFillSampler = (direction: CropFillDirection) => CropFillColor

const clamp = (value: number, low: number, high: number) => Math.min(high, Math.max(low, value))

// 0 below `from`, 1 above `to`, smooth between (a step when they meet).
export function cropFillSmooth(from: number, to: number, value: number): number {
  if (to <= from) {
    return value > from ? 1 : 0
  }
  const t = clamp((value - from) / (to - from), 0, 1)
  return t * t * (3 - 2 * t)
}

// 1 between `from` and `to`, falling to 0 over `edge` either side.
function band(from: number, to: number, edge: number, value: number): number {
  return cropFillSmooth(from - edge, from, value) * (1 - cropFillSmooth(to, to + edge, value))
}

function percent(value: number, maximum: number): number {
  if (typeof value !== 'number' || !Number.isFinite(value)) {
    return 0
  }
  return clamp(value, 0, maximum) / 100
}

// "#RRGGBB" as three 0-1 channels; white when the text is not a colour.
export function cropFillTint(tint: string): [number, number, number] {
  if (typeof tint !== 'string' || !/^#[0-9a-f]{6}$/i.test(tint)) {
    return [1, 1, 1]
  }
  return [1, 3, 5].map((index) => parseInt(tint.slice(index, index + 2), 16) / 255) as [number, number, number]
}

// The part of the generic eye image the game's cropped image covers. Eye 0 is
// the left: its outer edge is its left, the right eye's its right.
export function cropFillKeptRect(crop: Pick<CropSettings, 'top' | 'bottom' | 'outer' | 'inner'>, eye: 0 | 1): CropFillRect {
  const cut = (value: number) => (typeof value === 'number' && Number.isFinite(value) ? clamp(value, 0, 40) : 0) / 100
  const leftCut = eye === 0 ? cut(crop.outer) : cut(crop.inner)
  const rightCut = eye === 0 ? cut(crop.inner) : cut(crop.outer)
  return { left: -1 + 2 * leftCut, right: 1 - 2 * rightCut, down: -1 + 2 * cut(crop.bottom), up: 1 - 2 * cut(crop.top) }
}

// How far outside `kept` a point is, in tangent units; 0 inside and on it.
export function cropFillDistance(kept: CropFillRect, x: number, y: number): number {
  const dx = Math.max(kept.left - x, x - kept.right, 0)
  const dy = Math.max(kept.down - y, y - kept.up, 0)
  return Math.hypot(dx, dy)
}

// Where the head sees an uncanted eye's tangent-space point.
export function cropFillHeadDirection(x: number, y: number): CropFillDirection {
  return { azimuth: Math.atan(x), elevation: Math.atan(y / Math.hypot(x, 1)) }
}

// A box of directions from the head.
export interface CropFillField {
  azimuthMin: number
  azimuthMax: number
  elevationMin: number
  elevationMax: number
}

// Corner rounding. The opening a rounded fill leaves is one shape for both
// eyes, by direction from the head: a rectangle with elliptical corners in
// the box of directions both eyes' kept rectangles span, which is that box at
// rounding 0 and the ellipse inside it at 1. Each eye sees the part of it
// inside its own kept rectangle.
//
// For this shape alone the preview's eyes look a little outward, as a
// headset's do (each eye sees farther to its own side than toward the nose):
// with eyes that saw as far both ways, a crop of the outer edges would put
// the shape's ends on the nose sides, which no headset shows.
export const cropFillPreviewEyeTurn = 5 * Math.PI / 180

// Where the head sees a point of one of the preview's eyes, for the rounded
// opening: an angle to the right and an angle up, each measured against
// straight ahead on its own (`elevation` holds the second), so the eyes'
// straight edges are straight in them and any rounding rounds the corners.
export function cropFillOpeningDirection(eye: 0 | 1, x: number, y: number): CropFillDirection {
  return { azimuth: Math.atan(x) + (eye === 0 ? -cropFillPreviewEyeTurn : cropFillPreviewEyeTurn), elevation: Math.atan(y) }
}

// The outline as a CSS clip-path over the kept rectangle's box.
export function cropFillOutlineClipPath(outline: [number, number][]): string {
  const points = outline.map(([u, v]) => (u * 100).toFixed(2) + '% ' + (v * 100).toFixed(2) + '%')
  return 'polygon(' + (points.length ? points.join(', ') : '0 0') + ')'
}

export function cropFillKeptField(crop: Pick<CropSettings, 'top' | 'bottom' | 'outer' | 'inner'>): CropFillField {
  const field: CropFillField = { azimuthMin: Infinity, azimuthMax: -Infinity, elevationMin: Infinity, elevationMax: -Infinity }
  const include = (eye: 0 | 1, x: number, y: number) => {
    const direction = cropFillOpeningDirection(eye, x, y)
    field.azimuthMin = Math.min(field.azimuthMin, direction.azimuth)
    field.azimuthMax = Math.max(field.azimuthMax, direction.azimuth)
    field.elevationMin = Math.min(field.elevationMin, direction.elevation)
    field.elevationMax = Math.max(field.elevationMax, direction.elevation)
  }
  const steps = 16
  for (const eye of [0, 1] as const) {
    const rect = cropFillKeptRect(crop, eye)
    for (let i = 0; i <= steps; i += 1) {
      const x = rect.left + (rect.right - rect.left) * i / steps
      const y = rect.down + (rect.up - rect.down) * i / steps
      include(eye, x, rect.down)
      include(eye, x, rect.up)
      include(eye, rect.left, y)
      include(eye, rect.right, y)
    }
    // Where an edge crosses the eye's own axes: the exact extremes.
    const x = clamp(0, rect.left, rect.right)
    const y = clamp(0, rect.down, rect.up)
    include(eye, x, rect.down)
    include(eye, x, rect.up)
    include(eye, rect.left, y)
    include(eye, rect.right, y)
  }
  return field
}

const length = (x: number, y: number) => Math.sqrt(x * x + y * y)

// How far outside an ellipse about the origin (radii a, b > 0) a point of the
// first quadrant lies, and outside it the unit direction from the nearest
// point; under 0 inside.
function ellipseDistance(a: number, b: number, px: number, py: number): [number, number, number] {
  const level = length(px / a, py / b)
  if (level <= 1) {
    return [(level - 1) * Math.min(a, b), 0, 0]
  }
  let tx = Math.SQRT1_2
  let ty = Math.SQRT1_2
  for (let i = 0; i < 4; i += 1) {
    const ex = (a * a - b * b) * tx * tx * tx / a
    const ey = (b * b - a * a) * ty * ty * ty / b
    const r = length(a * tx - ex, b * ty - ey)
    const q = length(px - ex, py - ey)
    if (!(q > 0)) break
    tx = clamp(((px - ex) * r / q + ex) / a, 0, 1)
    ty = clamp(((py - ey) * r / q + ey) / b, 0, 1)
    const t = length(tx, ty)
    if (!(t > 0)) break
    tx /= t
    ty /= t
  }
  const distance = length(px - a * tx, py - b * ty)
  return distance > 0 ? [distance, (px - a * tx) / distance, (py - b * ty) / distance] : [0, 0, 0]
}

// The distance below, and outside the shape the unit direction (in azimuth
// and elevation) it grows fastest in.
function openingDistance(opening: CropFillField, rounding: number, direction: CropFillDirection): [number, number, number] {
  const halfWidth = 0.5 * (opening.azimuthMax - opening.azimuthMin)
  const halfHeight = 0.5 * (opening.elevationMax - opening.elevationMin)
  const fromX = direction.azimuth - 0.5 * (opening.azimuthMin + opening.azimuthMax)
  const fromY = direction.elevation - 0.5 * (opening.elevationMin + opening.elevationMax)
  const px = Math.abs(fromX)
  const py = Math.abs(fromY)
  const round = Number.isFinite(rounding) ? clamp(rounding, 0, 1) : 0
  const radiusX = round * halfWidth
  const radiusY = round * halfHeight
  // Past where a corner's curve starts, on both axes: the corner's ellipse.
  const cornerX = px - (halfWidth - radiusX)
  const cornerY = py - (halfHeight - radiusY)
  const outX = px - halfWidth
  const outY = py - halfHeight
  let distance = 0
  let nx = 0
  let ny = 0
  if (cornerX > 0 && cornerY > 0 && radiusX > 0 && radiusY > 0) {
    [distance, nx, ny] = ellipseDistance(radiusX, radiusY, cornerX, cornerY)
  } else if (outX > 0 && outY > 0) {
    distance = length(outX, outY)
    nx = outX / distance
    ny = outY / distance
  } else {
    distance = Math.max(outX, outY)
    if (outX > outY) nx = 1
    else ny = 1
  }
  return [distance, fromX < 0 ? -nx : nx, fromY < 0 ? -ny : ny]
}

// How far outside the rounded shape a direction lies, in radians; under 0
// inside. `rounding` is 0-1.
export function cropFillOpeningDistance(opening: CropFillField, rounding: number, direction: CropFillDirection): number {
  return openingDistance(opening, rounding, direction)[0]
}

// How far outside the rounded opening a point of an eye's tangent space lies,
// in tangent units; 0 inside it, and always 0 without rounding. The shape's
// distance is measured in directions and brought to tangent units by how fast
// it grows there.
export function cropFillRounded(fill: Pick<CropFillSettings, 'rounding'>, opening: CropFillField, eye: 0 | 1, x: number, y: number): number {
  const rounding = percent(fill.rounding, 100)
  if (rounding <= 0) {
    return 0
  }
  const direction = cropFillOpeningDirection(eye, x, y)
  const [here, awayX, awayY] = openingDistance(opening, rounding, direction)
  if (here <= 0) {
    return 0
  }
  const step = 1e-3
  const right = cropFillOpeningDirection(eye, x + step, y)
  const up = cropFillOpeningDirection(eye, x, y + step)
  const alongX = (awayX * (right.azimuth - direction.azimuth) + awayY * (right.elevation - direction.elevation)) / step
  const alongY = (awayX * (up.azimuth - direction.azimuth) + awayY * (up.elevation - direction.elevation)) / step
  const slope = length(alongX, alongY)
  return Number.isFinite(slope) && slope > 1e-3 ? here / slope : here
}

// The rounded opening's outline in one eye, for the preview's picture of the
// game's image: points clockwise from the top left, each 0-1 across and down
// the eye's kept rectangle. Null without rounding (the rectangle itself).
export function cropFillOpeningOutline(
  fill: Pick<CropFillSettings, 'rounding'>,
  crop: Pick<CropSettings, 'top' | 'bottom' | 'outer' | 'inner'>,
  eye: 0 | 1,
  rows = 32,
): [number, number][] | null {
  if (percent(fill.rounding, 100) <= 0) {
    return null
  }
  const kept = cropFillKeptRect(crop, eye)
  const opening = cropFillKeptField(crop)
  const width = kept.right - kept.left
  const height = kept.up - kept.down
  if (!(width > 0) || !(height > 0)) {
    return []
  }
  const inside = (x: number, y: number) => cropFillRounded(fill, opening, eye, x, y) <= 0
  // The shape is widest at its middle direction: a row's open part, if it
  // has one, holds that column.
  const turn = eye === 0 ? -cropFillPreviewEyeTurn : cropFillPreviewEyeTurn
  const middle = clamp(Math.tan(0.5 * (opening.azimuthMin + opening.azimuthMax) - turn), kept.left, kept.right)
  const edge = (y: number, from: number) => {
    if (inside(from, y)) return from
    let out = from
    let within = middle
    for (let i = 0; i < 24; i += 1) {
      const x = 0.5 * (out + within)
      if (inside(x, y)) within = x
      else out = x
    }
    return within
  }
  const left: [number, number][] = []
  const right: [number, number][] = []
  for (let row = 0; row <= rows; row += 1) {
    const v = row / rows
    const y = kept.up - v * height
    if (!inside(middle, y)) continue
    left.push([(edge(y, kept.left) - kept.left) / width, v])
    right.push([(edge(y, kept.right) - kept.left) / width, v])
  }
  return [...right, ...left.reverse()]
}

// How far (tangent units) the picture takes to fade in from the game's edge.
export function cropFillFadeDistance(fill: Pick<CropFillSettings, 'softness'>): number {
  return percent(fill.softness, 100) * cropFillMaxFadeDistance
}

// Opacity x brightness: what the picture's colours are multiplied by.
export function cropFillGain(fill: Pick<CropFillSettings, 'opacity' | 'brightness'>): number {
  return percent(fill.opacity, 100) * percent(fill.brightness, 200)
}

// The picture's colour at a point of an eye's tangent space, 0-1 per channel
// (black inside the opening). `sample` is the picture for the "image" style
// (none: black). `rounded` names the eye and cropFillKeptField of the crop:
// with it, and a rounding over 0, the opening is the kept rectangle less its
// rounded corners; without it, the kept rectangle.
export function shadeCropFill(
  fill: CropFillSettings,
  kept: CropFillRect,
  x: number,
  y: number,
  sample?: CropFillSampler,
  rounded?: { eye: 0 | 1; opening: CropFillField },
): CropFillColor {
  const dx = Math.max(kept.left - x, x - kept.right, 0)
  const dy = Math.max(kept.down - y, y - kept.up, 0)
  // The opening is what both the rectangle and the rounded shape leave: a
  // point is as far outside it as the farther of the two.
  const outside = rounded ? cropFillRounded(fill, rounded.opening, rounded.eye, x, y) : 0
  const distance = outside > 0 ? Math.max(Math.hypot(dx, dy), outside) : Math.hypot(dx, dy)
  const gain = cropFillGain(fill)
  if (distance <= 0 || gain <= 0) {
    return { red: 0, green: 0, blue: 0 } // the layer is blended over the game's image
  }
  const direction = cropFillHeadDirection(x, y)
  let color: CropFillColor = { red: 0, green: 0, blue: 0 }
  let grey = 1
  // The shapes start where the fade ends, so a soft edge fades the shape
  // nearest the opening in from black instead of hiding it.
  const fade = cropFillFadeDistance(fill)
  const shape = Math.max(distance - fade, 0)
  switch (fill.style) {
    case 'helmet': {
      // A lit lip at the opening, padding behind it, a seam, then the shell
      // darkening outward.
      const shell = 0.16 + 0.26 * (1 - cropFillSmooth(0.05, 0.45, shape))
      const lip = 1 - cropFillSmooth(0.008, 0.03, shape)
      grey = shell + lip * (0.85 - shell)
      grey *= 1 - 0.35 * band(0.137, 0.143, 0.004, shape)
      break
    }
    case 'visor': {
      // A dark frame with one bright line around the opening, ribs below it
      // and heavier corners.
      grey = 0.10 + 0.12 * (1 - cropFillSmooth(0, 0.5, shape))
      if (dx > 0 && dy > 0) {
        grey += 0.05
      }
      if (y < kept.down) {
        const phase = direction.elevation / (3.5 * Math.PI / 180)
        if (phase - Math.floor(phase) < 0.35) {
          grey += 0.07
        }
      }
      const line = band(0.035, 0.05, 0.004, shape)
      grey += line * (0.9 - grey)
      break
    }
    case 'halo': {
      // A dark cockpit, and the halo's bar arching over the opening: lowest
      // straight ahead, a tube lit along its middle.
      grey = 0.07 + 0.05 * (1 - cropFillSmooth(0, 0.4, shape))
      const above = y - kept.up - fade
      if (above > 0) {
        const lower = 0.015 + 0.10 * direction.azimuth * direction.azimuth
        const thickness = 0.11
        const across = (above - lower) / thickness
        if (across > 0 && across < 1) {
          const centred = 2 * across - 1
          grey = 0.2 + 0.6 * (1 - centred * centred)
        }
      }
      break
    }
    case 'image':
      if (sample) color = sample(direction)
      break
    default:
      // "color": the tint alone.
      grey = 1
      break
  }
  if (fill.style !== 'image') {
    color = { red: grey, green: grey, blue: grey }
  }
  const tint = cropFillTint(fill.tint)
  const shown = gain * cropFillSmooth(0, fade, distance)
  return {
    red: clamp(color.red * tint[0] * shown, 0, 1),
    green: clamp(color.green * tint[1] * shown, 0, 1),
    blue: clamp(color.blue * tint[2] * shown, 0, 1),
  }
}

// A neutral checker by direction, shown where the user's picture would be:
// the app does not read the file.
export const cropFillPlaceholderSample: CropFillSampler = ({ azimuth, elevation }) => {
  const cell = 7 * Math.PI / 180
  const grey = (Math.floor(azimuth / cell) + Math.floor(elevation / cell)) % 2 === 0 ? 0.5 : 0.3
  return { red: grey, green: grey, blue: grey }
}

// One eye's picture, `width` x `height` pixels as opaque 8-bit RGBA rows from
// the top (an ImageData's layout): black where the game's image is.
export function rasterizeCropFillEye(
  fill: CropFillSettings,
  crop: Pick<CropSettings, 'top' | 'bottom' | 'outer' | 'inner'>,
  eye: 0 | 1,
  width: number,
  height: number,
  sample?: CropFillSampler,
): Uint8ClampedArray {
  const pixels = new Uint8ClampedArray(Math.max(0, width) * Math.max(0, height) * 4)
  const kept = cropFillKeptRect(crop, eye)
  const rounded = percent(fill.rounding, 100) > 0 ? { eye, opening: cropFillKeptField(crop) } : undefined
  const stepX = 2 / width
  const stepY = 2 / height
  for (let row = 0; row < height; row += 1) {
    // Row 0 is the image's top: the field of view's upper edge.
    const y = 1 - (row + 0.5) * stepY
    for (let column = 0; column < width; column += 1) {
      const x = -1 + (column + 0.5) * stepX
      const color = shadeCropFill(fill, kept, x, y, sample, rounded)
      const offset = (row * width + column) * 4
      pixels[offset] = Math.round(color.red * 255)
      pixels[offset + 1] = Math.round(color.green * 255)
      pixels[offset + 2] = Math.round(color.blue * 255)
      pixels[offset + 3] = 255
    }
  }
  return pixels
}
