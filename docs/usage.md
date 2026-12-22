# Using VectorXR

This guide walks you through VectorXR from a fresh install to a working per-game setup.
For install steps and the project overview, see the
[README](../README.md).

VectorXR has two parts working together:

- the **desktop app**, where you configure everything, and
- the **OpenXR API layer**, which applies your settings at runtime while a VR app is running.

You do not need to keep the desktop app open for the layer to work — the layer reads the saved
config file directly. Settings are stored locally under `%LOCALAPPDATA%\VectorXR`.

## Online games with anti-cheat

Using VectorXR in online games with anti-cheat, including Star Citizen, is at your own risk, and
that includes your game account. Official releases are code-signed, and VectorXR has run under
Star Citizen's Easy Anti-Cheat in testing, but no game developer has endorsed it, and a developer
can change what its anti-cheat allows at any time.

Report problems with VectorXR, Frame Generation included, to VectorXR rather than to the game's
developer, and attach **Export Debug** from Home.

## What you see on first launch

![VectorXR Home tab on first run](screenshots/home.jpg)

The **Home** tab is a status dashboard:

- **System Health** shows whether the runtime is enabled and the VectorXR layer is registered.
  Use **View Health** for details or **Export Debug** to collect a support ZIP.
- The **Active overview** lists each enhancement's default profile and enabled custom profiles.
  An Active badge describes the saved configuration, not whether a VR application is running.
- In the sidebar, **App Settings** holds Home, Guides, Settings, **Applications**, Supporters, and About.
  Expand **Applications** for **Registry** and **Discovery**.
  **OpenXR Utilities** holds On-Screen Display, OpenXR Layers, and **Capture & Mirror**.
  Expand Capture & Mirror for the **Screenshots** and **Stabilized Mirror** pages. Its dot turns green
  when a screenshot binding is assigned or a mirror profile is enabled.
- **OpenXR Enhancements** has two groups. **Performance** holds Quadviews, Performance Crop, Turbo, and Frame
  Generation. **Look and Feel** holds Depth, Pivot, and Sharpening & Color. Select a group heading to
  collapse or expand it; the sidebar remembers your choice. A green dot marks an enhancement with an
  enabled profile.
- The bar at the bottom is the **save bar**. Changes you make are staged until you click **Save
  Changes** (or **Discard**). Watch this bar — nothing you change takes effect until it's saved.
- **Community & Announcements** provides access to the DienerTech Discord and Ko-fi support.

## How VectorXR decides what to apply

This is the core idea, so it's worth understanding before you start clicking. For each
Enhancement, settings resolve in layers:

1. **Runtime master switch** — *VectorXR Enabled* in **Settings**. If this is off, no
   Enhancement does anything, regardless of profiles, and the On-Screen Display, its bindings and
   sounds are off too. It is on by default. Switching it off during a session stops generated
   frames at once; a session's four-view layout, Frame Generation pacing and graphics bridge stay
   until the game restarts.
2. **Default Profile** — one baseline per Enhancement. It *applies to applications without an
   enabled custom profile*. Ships **off**. Turn it on when you want an Enhancement to apply
   broadly to anything you haven't given a specific profile.
3. **Custom Profiles** — each targets one or more registered applications. **The first enabled
   custom profile that matches the running app wins** — it turns that Enhancement on for that
   app and applies its settings, *even if the Default Profile is off*.

So there are two ways to turn an Enhancement on for a game:

- **Default Profile on** → applies everywhere that doesn't have a custom profile (simple, global).
- **A custom profile targeting that game** → applies only to that game, and overrides the default.

If two enabled profiles target the same app, the first enabled one wins, and the app warns you
about the conflict so it is never silent.

## Step 1 — Confirm the runtime is enabled

![VectorXR Settings tab](screenshots/settings.jpg)

Open **Settings** and check that **VectorXR Enabled** is on (it is by default). This is the
single master switch for all Enhancements at runtime.

While you're here:

- **Language** under **General** changes the app immediately. Choose **System (auto)** to
  follow the Windows display language, or choose a language explicitly. VectorXR includes English,
  Simplified Chinese, Russian, Spanish (Spain), Portuguese (Brazil), German, Japanese, French,
  Polish, Korean, and Traditional Chinese. On first launch the app uses the installer language;
  if it matches Windows, the app keeps following Windows. Without an installer choice it follows
  Windows, falling back to English if no supported language matches. The language preference is
  stored on this PC. Non-English catalogs are machine translated and welcome native-speaker review.
- **General** also holds the **Theme** (System / Light / Dark, stored on this PC only) and
  **Track discovered XR apps**, which is on by default. It records the executable name of OpenXR
  apps you launch so you can register them in one click later (see Step 2). All data stays local.
- **System Tray** (also under General, stored on this PC only) puts a VectorXR icon in the
  Windows notification area. Its menu shows the health status and holds the **VectorXR enabled**
  switch, the **Log level** (Info or Debug) and **Export Debug**; a change made there is saved
  at once. **On** (the default): closing the window keeps the app in the tray; exit with **Quit
  VectorXR** in the tray menu. **Off**: no icon, and closing the window quits the app. Starting
  VectorXR while it runs brings its window back. The app and tray are a settings helper, not the
  OpenXR layer: VectorXR works in your games with them closed, while **VectorXR Enabled** is on.
- **Input Devices** (also under General): **Rescan inputs** is for use in-game. It looks again for a
  controller connected mid-session that VectorXR didn't detect. VectorXR normally detects one when
  Windows reports it plugged in; it doesn't poll for missing controllers during a session, which
  stalled games.
- **Logging** sets the **Log Level** and **Log Retention**, opens the log folder with
  **View Logs**, and saves a support ZIP with **Export Debug**, the same as on Home.
- **Sound Feedback** sets the master volume for the activate/deactivate cues you can attach to
  bindings; **Test** plays a sample.
- **Config Files** moves your full configuration between machines or backs it up with
  **Import Config** / **Export Config**, shows where it is stored, and **Reset to Default**
  rebuilds the config and clears discovery data.

## Step 2 — Register the app you want to tune

![VectorXR Application Registry tab](screenshots/application-registry.jpg)

Custom profiles target apps by executable name, so first register the app in the **Application
Registry**. On first run it's empty ("No applications registered yet").

Two ways to add one:

- **Add Application** — enter the app manually (name + executable, e.g. `DCS.exe`).
- **From discovery (recommended)** — the **Where new apps come from** panel lists OpenXR apps
  VectorXR has *seen*. Launch your VR app once while VectorXR is active, come back, click
  **Refresh**, and register it in one click — no need to guess the executable name. Nothing here
  changes your settings until you actually register an app.

## Step 3 — Turn on an Enhancement

Open an Enhancement from the sidebar. Each one has the same shape: a **Default Profile** at the
top and a **Custom Profiles** list below. To apply it to the app you just registered, click
**Add Profile**, point the profile at that application, tune the values, and save. To apply it
broadly instead, just turn the **Default Profile** on.

The five Enhancements:

### Depth

![VectorXR Depth tab](screenshots/depth.jpg)

Depth adjusts virtual eye separation and projection convergence as one binocular system. Stereo
Depth controls perceived world scale; Convergence places the zero-parallax depth plane. The
collapsible **Tuning guide** summarizes the order below; it starts open until a Depth profile is
enabled.

- Begin with **Convergence at 0**. Move **Stereo Depth / World Scale** left to increase apparent
  scale when a cockpit feels miniaturized, or right for stronger stereo shape and a more compact
  world. Nearby geometry changes more visibly than the horizon. The normal range is ±25%; enable
  its explicit extended range only when you intentionally need the full ±100%.
- Once scale feels right, adjust **Convergence / Depth Plane** in small 0.1–0.5 steps. Negative
  moves the plane farther away; positive moves it nearer. The normal control is limited to ±5 for
  comfort. Enable the explicit extended range only for an existing profile or careful testing.
- **Depth Lock** preserves the tuned stereo image by restoring headset-native geometry when the
  projection layer is submitted, preventing the runtime from normalizing much of the pairing away.
  Compare it on and off at identical slider values; reduce intensity or disable it if comfort worsens.
- The live **Depth Pairing Map** shows which of the four Stereo Depth/Convergence combinations is
  active and explains both its benefit and comfort tradeoff. Negative Stereo Depth with negative
  Convergence can create a larger, more relaxed cockpit that better matches real-world proportions;
  positive Depth with negative Convergence keeps stronger stereo shape while giving it room;
  negative Depth with positive Convergence combines larger scale with a near working plane; and two
  positive values create the most compact, immediate presentation.
- Treat per-game profiles as independent calibrations. Different titles may need different
  quadrants—not merely small variations of one universal setting.
- The **Depth Toggle Binding** at the top lets you toggle Depth on/off at runtime for quick A/B
  comparisons in headset. Like the Depth Lock, Turbo, Turbo metrics capture, Frame Generation,
  and On-Screen Display toggles, it takes several bindings, one for each device you fly with (a
  HOTAS throttle's button and a HOSAS stick's, say); any one of them acts. The Quadviews
  in-headset shortcut takes one.
- Games with a **Force IPD**, virtual-IPD, stereo-separation, or
  world-scale setting can override Stereo Boost; disable that setting before testing Depth.
  In DCS, uncheck **Force IPD Distance** under **Options > VR**, fully restart DCS, and open
  **Depth Troubleshooting** for additional guidance if Stereo Boost still seems inactive.

### Pivot

![VectorXR Pivot tab](screenshots/pivot.jpg)

Pivot enhances head rotation for seated and flight-sim VR, letting you see further to the side or
up/down than your physical neck allows.

- Choose a **Profile behavior** for each enabled profile. **Enhanced Motion** amplifies natural
  head rotation with Continuous or Stepped response tuning. **Snap Views** uses bindings to select
  named, fixed poses relative to the captured Pivot origin.
- For **Enhanced Motion**, open **Activation** and choose an activation mode. *Toggle* and *Hold*
  require a keyboard, joystick, or HOTAS binding. *Always On* engages automatically; an optional
  activation binding suspends and resumes that automatic engagement.
- Every Pivot action accepts multiple bindings, so keyboard chords and device inputs can be mixed.
  **Origin Controls** has its own category: **Set Origin** captures the current head pose as the
  neutral seated origin; assigning it to the same input as the simulator's recenter action keeps
  both origins aligned. **Release Origin** clears that captured origin. Set Origin and Release
  Origin can each have multiple bindings too.
- Select a **Nudge Set** to layer reusable fixed-step yaw and pitch adjustments after the profile's
  main behavior. A linked set can be shared by several profiles, while **Copy** creates an
  independent starting point for different bindings or step sizes.
- Choose **Continuous** response for multiplier-based motion, then tune **Yaw** and **Pitch**
  independently with rotation **Multiplier**, **Deadzone**, and **Max Extra** degrees. A shared
  **Smoothing** value softens continuous motion.
- Choose **Stepped** response to add fixed rotation at angle thresholds. Yaw and pitch each have
  independent **Deadzone**, **Step Trigger**, **Step Amount**, **Hysteresis**, and **Max Extra**
  controls. **Instant** transitions land directly on each step; **Glide** uses one bounded,
  fixed-duration transition that settles without overshoot.
- **Advanced axes** can tune left, right, up, and down independently. Continuous and Stepped keep
  separate directional values, so switching response modes does not discard either setup.
- In Continuous response, **Deadzone Transition** gradually increases sensitivity over the
  specified number of degrees beyond the deadzone. For an 8° deadzone and a 4° transition,
  movement stays 1:1 through 8° and reaches the configured sensitivity at 12°. The ease-in costs
  some reach: beyond the transition, the extra rotation is transition/2 × (multiplier − 1) lower
  than with a hard deadzone, as if the deadzone were half the transition wider. With a 2×
  multiplier, the example adds 10° of extra rotation at 20° instead of 12°. **0°** preserves the
  original response. This angle-based transition is separate from tracking Smoothing.
- Enable **Position Assist** in Motion settings to add sideways lean, height, and forward/back
  movement as you turn. **Start angle** and **Full-offset angle** define the physical head-angle
  range; offsets ease in, stop at their configured maximum, and return toward zero at neutral.
  **Starting points** fill in values to tune from: **Gentle** leans 12 cm toward the
  turn and rises 4 cm between 20° and 70° of head turn, **Strong** leans 20 cm and rises 8 cm
  between 15° and 60°, and **No movement** clears every offset. Keep the start angle beyond your
  normal panel scan, and set the full-offset angle near where you stop turning.
  Basic sideways lean mirrors left/right. **Advanced directions** supplies independent signed
  offsets for turning left/right and looking up/down. Physical leaning remains available at 1:1.
  Offsets stay level with the horizon and face your seated origin's heading, even when the origin
  was captured looking down; inside a stacked Snap View they face the snapped view instead.
- Enable **Apply Enhanced Motion to Snap Views** on a custom Enhanced Motion profile to keep its
  motion running inside a Snap View profile for the same application. Configure and enable both
  custom profiles for that application; custom profiles replace the default profile, so the
  default profile cannot combine the two. Motion can already be active when you select a snap, or
  you can activate it while snapped. The snap captures a temporary physical head reference, so
  assisted movement works around that pose without altering the normal Pivot origin; switching
  between opted-in motion profiles keeps that reference. Leaving the snap returns to ordinary
  motion, and disabling motion leaves the snap selected. Engaging a motion profile without this
  option while a snap is selected keeps the snap and makes it exclusive, as Snap Views always
  behaved: the stacked motion eases out, and leaving the snap restores the state from before it.
- Pivot's OSD adds a second line for snap state when the application has Snap Views. **Stacked**
  indicates that both effects are applied. The lines also report Position Assist, nudges, and
  snap entry/return transitions.
- The **Activation Ramp** (default 0.35s) eases Pivot in and out when it engages or disengages
  rather than snapping the view.

In every Pivot mode, including Nudges and Snap Views, physical leaning follows the rotated view
at 1:1 scale. **Set Origin** supplies the fixed seated position for this movement. Without a captured
origin, Pivot uses your head position when it first engages and keeps it until fully disengaged.
Set the origin again after recentering the simulator or changing your seated position. When you
reset or recenter your view in SteamVR, Oculus, or Pimax, Pivot re-anchors its seated position
automatically, so leaning stays centered on where you now sit.

#### Setting up Snap Views

![Pivot Snap Views list with the four-view preset](screenshots/pivot-snap-views.jpg)

1. Enable the default Pivot profile, or add and enable a custom application profile.
2. Set **Profile behavior** to **Snap Views**, then choose **Edit Snap Views**.
3. Select **Create 4-view preset** for Look Left, Look Right, High 12, and Check Six, or use
   **Add Quick View** to build your own list.
4. Edit each view to set yaw, pitch, transition time, and optional right/left, up/down, and
   forward/back position offsets. Negative yaw turns left; positive yaw turns right.
5. Add at least one binding to every view you want to use. **Hold** returns when released;
   **Toggle** stays active until pressed again or another Snap View takes over.
6. Configure **Set Origin** under Origin Controls and align it with the simulator's recenter action.
   Snap View poses and position offsets are measured from that captured origin.
7. Save the configuration, enter VR, set the origin, and test the views from a comfortable seated
   posture. Reorder the list when binding priority or presentation order needs to be clearer.

![Editing a Pivot Snap View](screenshots/pivot-snap-view-editor.jpg)

Snap Views keep natural head movement around the selected pose; they do not lock the headset.
Normally a Snap View temporarily replaces Enhanced Motion and returns smoothly to the underlying
state on exit. With **Apply Enhanced Motion to Snap Views** enabled on the active motion profile,
rotation assistance and Position Assist continue around the snapped pose. A view with no binding
is inert. Shared Nudge Sets are processed once; the snapped profile owns profile-following nudges
while its view is selected.

#### Setting up Nudges

![Editing the Standard Nudges set](screenshots/pivot-nudges.jpg)

1. Select **Standard Nudges** in the profile's **Nudge Set** menu, or choose **Copy** when the
   profile needs its own steps or bindings.
2. Choose **Edit**, set the yaw step, pitch step, and transition duration, then add bindings for
   Yaw Left, Yaw Right, Pitch Up, Pitch Down, and Center Nudge Offset.
3. Leave **Allow while Pivot is inactive** off when nudges should follow the linked profile. Turn it
   on when those bindings should maintain a global view offset even with no linked profile engaged.
4. Save and test. Directional presses accumulate and oppose one another; **Center Nudge Offset**
   clears the accumulated yaw and pitch. Offsets are limited to ±180° yaw and ±85° pitch.

Editing a shared Nudge Set updates every profile linked to it. Nudges are applied after Enhanced
Motion, and a selected Snap View uses its own linked Nudge Set while active. When the snap and the
motion it returns to share a Nudge Set, the nudges carry over; otherwise they ease out with the
snap.

### Pivot FAQ

**Why does my Snap View do nothing?**

Enable the containing profile, give the view at least one binding, save, and confirm that the
profile targets the running application. Capture an origin before relying on position offsets.

**Should I use Hold or Toggle?**

Use **Hold** for a temporary glance that returns as soon as the control is released. Use **Toggle**
when you want to stay in the view hands-free; press it again or select another Snap View to leave.

**Does a Snap View lock my head?**

No. It moves the origin-relative target while preserving 1:1 natural head motion around it.

**Why do nudges stop when Pivot disengages?**

That is the default safety behavior. Edit the Nudge Set and enable **Allow while Pivot is inactive**
if its bindings should adjust and retain the global offset without an active linked profile.

**Should profiles share a Nudge Set?**

Share one when the same step sizes and bindings should apply everywhere. Use **Copy** before editing
when a profile needs independent controls; linked edits intentionally affect every user of a set.
Pivot and Quadviews are built to work together: because VectorXR computes both in one layer, the
foveated focus region stays locked to your gaze even while Pivot rotates your view. This
combination is VectorXR's signature capability — see [Why VectorXR](../README.md#why-vectorxr).

**Does Pivot work with MSFS 2024's built-in eye-tracked foveation?**

Yes. Pivot preserves eye direction relative to the headset so the high-resolution region
stays aligned with your gaze as the camera turns. Enable foveated rendering in MSFS 2024
and eye tracking in your headset software. MSFS handles its own foveated rendering;
VectorXR's Quadviews provider is not required for this path.

### Quadviews

![VectorXR Quadviews tab](screenshots/quadviews.jpg)

Quadviews drives foveated-style rendering, concentrating detail where you are looking. It is
marked **Experimental** and currently targets **D3D11 and D3D12 quadview-capable apps**. Enabling the
VectorXR module does not make an ordinary stereo game render four views: the game must request
OpenXR quad-view rendering first. DCS is the primary tested title. Other D3D11 and D3D12 games may work
only if they implement the same functionality; the graphics API alone does not imply compatibility.
Likely, but unconfirmed, candidates include **Pavlov VR**, **VAIL VR**, **The 7th Guest VR**,
and **Kayak VR: Mirage**.

For the recommended **DCS + synthesized VectorXR Quadviews** path, set:

- **DCS > Options > VR > Use Quad View:** on.
- **DCS > Options > VR > Use Eye Tracking:** on for gaze-tracked focus; otherwise VectorXR can
  use head/static focus.
- **VectorXR OpenXR layer:** enabled, with a Quadviews default or DCS profile enabled and saved.
- **Pimax runtime quadviews:** off. In Pimax Play or Pimax EVO, turn **Native Pimax Quad Views**
  off so VectorXR can provide Quadviews and keep the focus region aligned with Pivot. Native Varjo
  Quadviews is different and remains runtime-driven.
- **`XR_APILAYER_MBUCCHIA_quad_views_foveated`:** disabled while VectorXR is the quadviews
  provider. Run one quadviews provider at a time.
- **OpenXR Toolkit:** disabled for DCS, or set to bypass DCS. Toolkit supports two views only,
  and VectorXR is usually registered below it, where Toolkit would get DCS's four quad views. In
  that order VectorXR keeps Quadviews off, so DCS runs stereo; the log says so, and the OpenXR
  Layers page shows a warning.

Restart DCS after changing its VR settings, the active OpenXR runtime, or API-layer state.
The page's collapsible **Setup guide** repeats this checklist and the compatible titles; it
starts open until a Quadviews profile is enabled.

#### Live tuning and restarts

- **Fully live:** Horizontal Offset, Vertical Offset, Smoothing, Deadzone, Eye Tracking
  Correction, Foveate Sharpness, and Transition Thickness. Tracking Mode is live too, except that
  switching to Eye tracked needs a game restart when the game started in Head tracked mode.
- **Restart required for complete effect:** Focus Width, Focus Height, Focus Resolution,
  Peripheral Resolution, and turning Quadviews or a Quadviews profile on or off. Width and height
  move the visible focus window immediately, but DCS keeps its existing texture dimensions and
  pixel workload until restart. Focus Resolution also keeps DCS's existing focus textures;
  values above 100% may resize VectorXR's output canvas and cause a temporary frame-rate hitch.

VectorXR now defers Quadviews enable/disable changes while an OpenXR session is active. Saving is
safe, but the running game keeps its launch-time state until it exits.

- **Focus Window** sets the size and offset of the high-detail region; **Resolution** sets
  **Foveate** (inner) and **Peripheral** (outer) resolution as a percentage of your headset's
  resolution (100% = headset default).
  Focus Resolution supports 50–300% and Peripheral Resolution supports 10–150%, both in 1% steps.
  VectorXR's full-view output image grows with Focus Resolution so the focus inset stays sharp:
  above 200% the app shows a warning, and 300% needs about 9× your headset's pixels in GPU memory
  and compositing, on top of the game's render cost. Runtime texture limits still apply.
- The budget indicator at the top right estimates render cost *before* you launch — it reads as a
  **% of stereo pixels** and is color-coded, with a "Detrimental" warning when you exceed budget.
  Watch it while tuning to keep performance positive.
- **Tracking** controls eye-tracked focus (mode, smoothing, deadzone). Quadviews also depends on
  the headset runtime exposing eye-gaze support. If it does not, VectorXR falls back to
  head/static focus.

#### Eye-tracking correction and dimensions

Leave **Eye Tracking Correction** on **Default** when gaze follows your eyes correctly.
Try **Flip Z Only** if the focus region moves backwards on your setup. Save the change and
check gaze direction in the diagnostic visualization before tuning offsets or smoothing.

While a Quadviews game is running, hover the **Dimensions** indicator beside estimated
savings to see submitted peripheral and focus resolutions and allocated texture sizes.
These readings describe the current session, not previous runs or unsaved settings.
Resolution changes may require a game restart before the measured sizes change.

#### Diagnostic visualization

![Quadviews diagnostic overlay guide](screenshots/quadviews-overlay-guide.jpg)

The **In-headset diagnostics** card provides two ways to control the calibration view:

- Assign an **In-headset shortcut** and press it in-game to toggle the visualization.
- While a synthesized Quadviews session is active, use **Show visualization** or **Hide
  visualization** in the VectorXR app for live control. **No active synthesized Quadviews session**
  means there is not currently a compatible session for the app to control.

The visualization starts hidden each OpenXR session. Select **How to read the overlay** for an
interactive field guide that maps the picture and common symptoms to the relevant settings. The
in-headset view labels the rendered regions and tracking pipeline with color:

- Blue tint: peripheral image; amber tint: blended transition band.
- Green focus outline: focus window with tracking available; red: eye tracking unavailable and
  VectorXR is holding or returning from the last valid gaze.
- White cross: head-forward center; magenta ring: configured horizontal/vertical offset.
- Cyan ring: raw eye gaze; yellow cross: gaze after deadzone and smoothing.

The diagnostic view is available only for VectorXR's synthesized D3D11 and D3D12 Quadviews. It is not
currently supported on Varjo headsets, where the Varjo runtime owns native composition. In a D3D11
game such as DCS with Frame Generation on, Frame Generation composes the quad views itself and draws
the same visualization into every frame it shows, real and generated. In the rare session where
Frame Generation generates frames from the composed image instead, the visualization stays off and
the app and the binding refuse it: Frame Generation would read the overlay as motion. To use it
there, turn Frame Generation off for the game and restart the game; turning Frame Generation off
in a running game, or with its A/B toggle, does not make it available.

Quadviews and Pivot are designed to compose: unlike running separate foveation and neck-assist
layers, VectorXR keeps the foveated focus region aligned with your gaze while Pivot rotates the
view. See [Why VectorXR](../README.md#why-vectorxr).

### Quadviews FAQ

**Can Quadviews improve any OpenXR game?**

No. The game must request quad-view rendering. DCS is the main tested example. VectorXR's
synthesized path also requires D3D11 or D3D12; the renderer by itself is not enough.

**Which quadviews provider should I enable?**

Choose one software provider. For synthesized VectorXR Quadviews, disable Quad-Views-Foveated;
on Pimax, also disable Native Pimax Quad Views. Native Varjo Quadviews remains runtime-driven. If
you deliberately use Quad-Views-Foveated instead, leave the VectorXR Quadviews profile off;
VectorXR can remain enabled for Pivot or Depth, with Quad-Views-Foveated ordered above it.

**Why is the focus region following my head instead of my eyes?**

Turn on **Use Eye Tracking** in DCS and eye tracking in the headset software. The active OpenXR
runtime must expose eye-gaze data to the layer; otherwise head/static focus is the safe fallback.

If the runtime connects eye gaze but sends no gaze for 10 seconds while the game has focus, the
VectorXR log says the headset's eye tracker isn't delivering data. Check that eye tracking is on
and calibrated in the headset's software; toggling eye tracking off and on there can restart a
stuck tracker.

On SteamVR, a desktop or app window floating in VR (for example on Steam Frame) takes input focus
from the game. VectorXR keeps using your gaze then whenever the runtime still provides it; when
it doesn't, the focus centres on your head until the game has focus again.

**Why does eye-tracked focus move backwards?**

Try **Eye Tracking Correction → Flip Z Only** in the matching Quadviews profile.
This changes how backwards-facing driver gaze rays are corrected. **Default**
preserves the existing behavior; leave it selected when gaze movement is correct.

**Why did a saved setting appear to do nothing?**

Confirm that the game has Quad Views enabled, the correct VectorXR profile matches its executable,
and only one provider is active. Check whether the control is marked **Restart required**.
API-layer, runtime, and in-game VR changes also require a full game restart.

**Why is Show visualization unavailable?**

Live app control requires an active VectorXR synthesized Quadviews session (D3D11 or D3D12). Start a compatible
quad-view application with the VectorXR profile enabled. A game that starts its session with ordinary
stereo views (Quadviews off in the game's own settings) has no quad views to visualize, so the button
stays disabled and the in-headset shortcut does nothing. Native Varjo composition does not expose
this visualization; the saved in-headset shortcut also begins each new session with the overlay off.
It is also unavailable in the rare session where Frame Generation generates frames from the composed
image instead of composing the quad views itself, and the app reads **Unavailable in the active
OpenXR session**: turn Frame Generation off for the game and restart the game to use it there.

**Why do overlays such as OpenKneeboard look jagged at the edges of my view on Varjo?**

On Varjo headsets, the Varjo runtime draws overlays into the same views the game renders, at their
resolution. Outside the focus area an overlay therefore gets your **Peripheral** resolution, and
fine text aliases at low values. VectorXR does not change the overlay itself. Raise Peripheral
(100% matches Varjo's default) if overlays in your peripheral vision matter more than the
performance gain.

**What else should I disable while troubleshooting?**

Avoid overlapping features: DCS **Force IPD Distance** can mask Depth, another tool's Turbo mode
can conflict with VectorXR Turbo, and runtime-native quadviews such as Pimax's does not currently compose with Pivot.
Re-enable extras one at a time after the base setup works.

### Turbo

![VectorXR Turbo controls with Safety enabled and the default profile off](screenshots/turbo.jpg)

Turbo is an opt-in frame-pacing override for games whose main thread is being held back by the
OpenXR runtime's wait behavior. It is compatibility-sensitive, so keep the default profile off
and enable it only for applications where an in-headset A/B comparison demonstrates a benefit.

#### Set up Turbo for a game

1. Register the game's executable in **Application Registry**.
2. On **Turbo**, leave **Default Profile** off and add an enabled **Custom Profile** for
   that application. Default On applies Turbo to applications without a custom profile.
3. Keep **Turbo Safety** enabled. Open **Runtime Behavior** and start with **Mode** on
   **Auto · stability-first**. Auto picks a stable strategy, not necessarily the fastest one.
4. Use **In-game Turbo Toggle > Edit Binding…** to assign a keyboard or controller control,
   then click **Save Changes**. The binding works only where Turbo is enabled in the
   application's profile; it can also retry after a safety block or suspension.
5. Launch the game and compare Turbo on/off in the same scene. Use **Performance Diagnostics**
   to compare FPS, frame times, and pacing waits alongside what you see in the headset.

![Turbo custom profiles with the VectorXR and Toolkit-style strategies](screenshots/turbo-profiles.jpg)

Each custom profile has a **Strategy**: **VectorXR** (VectorXR's own Turbo, following Runtime
Behavior), **Toolkit-style** (recreates the timing of OpenXR Toolkit's Turbo Mode), or **Custom**
(Toolkit-style with your own values under **Advanced timing**). Toolkit-style and Custom are
experimental and take effect after a game restart. The profile's application assignments also
scope its strategy; there is no separate experiment application picker. See
[Turbo timing experiments](turbo-experiments.md) for what each advanced control changes.

To find the best strategy for a game, test one strategy per launch. In each flight, capture Turbo
on and Turbo off with the in-game toggle, then compare the gain in **Performance Diagnostics**,
which labels each flight with the strategy it used. Try Async and Sequenced in Runtime Behavior,
then Toolkit-style, and keep the one with the best gain and 1% lows and no stalls.
The first matching enabled profile takes priority. To compare profiles for the same game, enable
the intended profile, save, and relaunch the game. Timing remains fixed for that VR session.
Timing experiments saved by pre-release 0.18 builds migrate into the matching custom profiles;
unassigned timing is offered as **Use saved timing in this profile** and is not applied to any
game until selected and saved.

Do not combine VectorXR Turbo with another pacing override such as OpenXR Toolkit Turbo Mode.
VectorXR [Frame Generation](#frame-generation-experimental) also takes over pacing: Turbo stays
off in sessions where it runs.
Turn Turbo off if you see a Waiting overlay, black frames, persistent stutter, or broken
reprojection. A mid-session toggle can briefly hitch while timing resynchronizes.

Turbo enablement can apply after **Save Changes** while an OpenXR application is already
running, provided the VectorXR layer was loaded at launch. The in-game binding switches
between off and the active pacing strategy. Live enablement followed by repeated
off/Async toggles has been observed in DCS; this does not establish compatibility for
every game/runtime combination. Experimental timing settings are latched at session
start and still require a relaunch. Quadviews activation also requires a relaunch.

After Turbo establishes a frame pipeline, switching it off with the in-game toggle restores
runtime-paced application waits while preserving ownership of the pending frames, so
switching it back on resumes immediately. This applies to both Async and Sequenced pacing
and avoids unmatched begin/end calls during a live toggle. If Turbo Safety suspends Turbo,
Turbo is disabled in settings, or the runtime stalls while Turbo is off, an Async pipeline
instead hands its frames to pacing on the game's own frame thread for the rest of the
session; the next launch starts from your configured strategy again. An off interval in the
same session measures re-coupled pacing; use a fresh session with Turbo disabled to compare
against a session in which Turbo never established a pipeline.


#### Runtime Behavior

![Turbo Runtime Behavior with automatic strategy selection](screenshots/turbo-runtime-behavior.jpg)

**Auto** starts with **Async**, which overlaps the runtime wait with game work. If Async
stalls or repeatedly rejects frames, Auto tries **Sequenced**, which supports runtimes
that need waiting and submission to remain together. A strategy is remembered after
**60 seconds of stable play**. There are no built-in runtime/headset strategy mappings.

**Runtime Decisions** shows learned results and per-runtime overrides. Leave overrides
on Auto for discovery; forced Async or Sequenced and manual runtime pins take precedence.
A full strategy retest needs a relaunch in Auto without a manual override. An established
Sequenced session keeps that strategy until relaunch even if you change the setting.

#### Turbo on SteamVR

SteamVR refuses a frame whose display time is older than the previous frame's prediction, and
drops it. Turbo's frame pipelining could submit such frames, most often in DCS; before 0.20,
three in a row switched Turbo off for the session, with **XR_ERROR_TIME_INVALID** in the log.
VectorXR 0.20 never submits a display time SteamVR will refuse, and in both Async and Sequenced
pacing it gives the game the timing of the refresh its frame will actually reach, so Turbo runs on SteamVR like on
other runtimes. Runtimes that accept older display times, such as Pimax's, behave as before.

Turbo removes no runtime-enforced FPS cap, and still depends on the game, headset, driver, and
runtime. Compare both frame times and presentation when testing. Turbo keeps runtime
reprojection such as SteamVR Motion Smoothing or ASW from working, so use one or the other.

#### Turbo Safety

![Turbo Safety page with automatic protection and blocked setups](screenshots/turbo-safety.jpg)

Open **Details…** on the Turbo page's **Turbo Safety** card (**Review…** when setups are
blocked). The **Enabled/Disabled** switch appears both on that card and under **Automatic
protection** on the Safety page; both edit the same global setting. Protection is enabled by default. Click **Save Changes** after changing it.

An interrupted session or repeated runtime fault can hold Turbo off for the same application
and runtime setup, including its headset and graphics configuration. Turbo remains enabled
in the profile so the in-game binding can retry it. A forced exit or unrelated crash can
also leave an interrupted-session record; a block does not prove Turbo caused a crash.

Turbo never stops the game's frames. If the runtime rejects or fails a frame call, VectorXR
re-establishes a valid runtime frame on the game's own frame thread and continues with
Sequenced pacing for the rest of that session. A runtime frame wait that is late but completes
is waited for; one that does not complete within two seconds drops that single frame, and
frames resume as soon as the runtime catches up. These events appear in the **Fault log** as
recovered and do not block Turbo. After three consecutive failed frame calls, Auto tries
Sequenced pacing, or Turbo suspends for the session; either way frames continue at the
runtime's own pace.

The page shows live Turbo status when a game is running, **Blocked setups**, and a separate
**Fault log**. The overview's block/fault counts describe recorded history, not whether Turbo
is currently rendering frames. A block marked **Bypassed** is retained but is not enforced
by the saved global or per-profile Safety settings.

| Control | What it changes |
| --- | --- |
| In-game Turbo toggle | Retries Turbo for the running application after a block or suspension. A full strategy retest still requires relaunching. |
| **Details** | Opens the fault reason, recorded time, pacing mode, runtime, headset, graphics API, and process ID where available. |
| **Clear & retest** | Clears the selected setup's block and its runtime's learned pacing decision, while retaining fault history. Relaunch in Auto without a manual override to test Async and then Sequenced if needed. |
| **Clear Logs** | Removes recorded fault history. It does **not** clear safety blocks or learned pacing decisions. The button is disabled when there are no faults. |
| Global **Turbo Safety: Disabled** | Bypasses persistent protection, including previous blocks. Live pacing fallback can still suspend a failing session. Save to apply. |

Retry only after the session is stable. If the game is stuck, close and relaunch it;
Safety cannot unblock a driver call already in flight.

#### Per-application Safety override

For an application-specific exception, open its custom Turbo profile and check
**Bypass Turbo Safety for these applications**, then **Save Changes** (see the profile
screenshot above). Leave this unchecked to use the global protection setting. The bypass
applies only to that profile's applications; it does not turn off live pacing fallback or
delete history.

#### Fault logs and support exports

Faults remain available after a retry. For an unclean exit, the recorded timestamp is the
last Safety marker, not a confirmed crash time. The Turbo Safety screenshot shows an empty
**Fault log**; recorded faults add rows with **Details** controls.

Before clearing logs, use **Home > Export Debug** to save an **Export Debug Information** ZIP
when reporting a problem. It includes Turbo metrics, pacing decisions, safety records,
live and saved runtime diagnostics, current and saved settings, and retained VectorXR logs.
VectorXR keeps the last Turbo and Frame Generation status of a game that crashed or was closed
from Task Manager for at least a day, so an export made after relaunching the game still
includes it.
With Debug logging, the export also includes continuous recent frame-call history, up to three
frozen snapshots taken at stalls, faults, and recoveries, and, with Frame Generation on, up to two
snapshots taken when Dynamic stands down or the runtime holds frames to half rate, plus a
frame-by-frame Frame Generation trace (`*.framegen-trace.csv`) written beside the session's log.
These recorder files and traces follow the configured log retention.

The export takes two sessions in full: the two newest that reached a VR session (MSFS 2024 first
starts a short probe instance whose log does not count), or the two newest logs when none did.
Logs are captured after the settings and runtime files, in this order, so the size limits cut
the last ones first: every session log, newest first, with each of the two sessions' incident
snapshots and recent history right after its log; then those two sessions' Frame Generation
snapshots; then the Frame Generation trace of the newer of them that has one (no other trace is
exported); then the older sessions' recorder files.
Raw capture is limited to 8 MiB per file and 64 MiB total. A log or trace over its limit keeps
its start (the session header, or the trace's column names) and its end, with a marker where the
middle was left out; the ZIP inventory lists any unavailable or limited files. The ZIP is
compressed; logs typically shrink to about a tenth of their size. Review the ZIP for private
information before sharing it.

Each session's log names the hardware it runs on, right after the runtime creates the VR
session, in a line starting `Session graphics:`. It gives the graphics API, the graphics card
(`adapter`) and its PCI vendor ID, the driver version (in NVIDIA's numbering as well on NVIDIA
cards; Vulkan games add `vulkanDriver`), the card's dedicated video memory, the process's video
memory budget and what it uses at that moment, and the OpenXR runtime's name and version.
Direct3D 11 and Vulkan games with Frame Generation on log a second line for the Direct3D 12
device Frame Generation runs on. A value that could not be found reads `unknown`, and the line
ends with the reason. When a Vulkan game's card cannot be identified exactly, it is matched by its
PCI vendor and device ID instead, and the line ends by saying so.

### Frame Generation (experimental)

Frame Generation adds generated frames between a game's frames, so the headset gets a fresh
image every refresh even when the game renders fewer. With the default **Dynamic**
[frame rate](#frame-rate-dynamic-or-fixed) the game runs as fast as it can and generated frames
fill the refreshes in between; a **Fixed** rate holds the game at a fraction of the refresh rate
instead (2x, 3x, 4x, or Auto).

![VectorXR Frame Generation page](screenshots/framegen.jpg)

Generated frames come from GPU optical flow measured on the final color images the game
submits. VectorXR removes your head rotation from the flow before matching, because the
runtime's own reprojection already handles head rotation, so the flow follows world,
vehicle, and object motion.

Frame Generation is experimental. Keep the Default Profile off and enable it per game after
comparing it in the headset. It is developed and tested mainly on one PC, and beta testers have
also run it on Varjo headsets and on Steam Frame through SteamVR:

- **GPU:** NVIDIA GeForce RTX 5090.
- **Headset and runtimes:** Pimax Crystal Super on PiOpenXR, Pimax's OpenXR runtime, and on
  SteamVR.
- **Games:** DCS (Direct3D 11 with quad views), MSFS 2024 (Direct3D 12), and Star Citizen
  (Vulkan).

AMD and Intel GPUs are untested. The **Shader** motion source is vendor-neutral, but Direct3D 11
and Vulkan games reach Frame Generation through bridges that share their images with a Direct3D 12
device, and those bridges have not been verified on AMD. Frame Generation also needs video memory
for the frames it keeps: see [Video memory](#video-memory).

In Star Citizen and other online games with anti-cheat, Frame Generation, like the rest of
VectorXR, is at your own risk: see [Online games with anti-cheat](#online-games-with-anti-cheat).
Report Frame Generation problems to VectorXR rather than to the game's developer.

#### Set up Frame Generation for a game

1. Turn off runtime smoothing for the game, in the runtime and in the headset's own software:
   **SteamVR Motion Smoothing**, **Pimax Smart Smoothing**, **Virtual Desktop SSW**, or **Meta
   ASW**. They fight Frame Generation's pacing. See
   [When the runtime holds frames to half rate](#when-the-runtime-holds-frames-to-half-rate) for
   where these settings are.
2. Keep the runtime at full refresh. Do not halve the frame rate with Pimax Play's **Lock Frame
   Rate to Half Refresh Rate** or a frame limit in SteamVR's **Throttling Behavior**: Frame
   Generation lowers the game's rate itself and needs the headset running at its full refresh
   rate.
3. Get the game to half the refresh rate on its own first: at least 45 fps at 90 Hz, with Frame
   Generation off (the On-Screen Display shows it). Frame Generation can take a game from half
   the refresh rate to full, but it cannot do that first half: below it, each generated frame
   covers a longer gap and artifacts grow quickly. Lower the game's graphics settings, its
   upscaler's quality mode, or the runtime's render resolution until it holds. High-resolution
   headsets at 100% render resolution can ask for several times a 4K monitor's pixels per eye.
4. Register the game's executable in **Application Registry**.
5. On **Frame Generation**, leave **Default Profile** off, click **Add Profile**, and assign the
   game. An enabled matching custom profile turns Frame Generation on for that game even when
   the Default Profile is off.
6. Start with the default settings (**Mode: Interpolate**, **Frame rate: Dynamic**, **Motion
   source: Shader**), then click **Save Changes**. On an NVIDIA RTX GPU, try **NVIDIA hardware**
   as the motion source: Interpolate uses it at every frame rate, Dynamic included, and with
   **Fall back to Shader when hardware flow can't keep up** on (the default) switches to Shader
   while the hardware can't keep pace. **Extrapolate**, which has the lowest latency, looks best
   with NVIDIA hardware.
7. Restart the game. Turning Frame Generation on, for the Default Profile or a custom profile,
   takes effect at the next launch. Turning it off applies to a running game at once: frames
   pass straight through.
8. Confirm it is running: with the **On-Screen Display** on, **FG ON** appears beside its FPS
   value with the frames per second the headset shows. You can also set **Diagnostic view** to
   **Generated-frame tint**.
9. Optional: use **A/B toggle > Edit Binding…** to assign a keyboard or controller input, then
   switch generated frames off and on in the same scene to compare.

Frame Generation engages a few seconds after the game starts rendering steadily. Loading
screens and other frames without a rendered image pass straight through, and generation
resumes once the game renders steadily again. If the runtime rejects a generated frame, the
GPU work fails repeatedly, or the game keeps starting frames before the previous one ends,
Frame Generation pauses. It retries by itself after a few seconds, up to three times per
session, and the A/B toggle retries at any time. **Unavailable** means the session cannot generate frames at all, for example
because the game renders into multisampled or unusual swapchain formats; the reason appears in
the OSD and in the live status.

The page's collapsible **Setup guide** repeats this checklist; it starts open until a Frame
Generation profile is enabled. **In-headset controls** lists running VR applications with
their live Frame Generation status, in the On-Screen Display's words: **On** (with the mode,
frame rate, and game-to-headset frame rates), **Standby** (frames pass straight through and
nothing is generated: the game holds the refresh rate on its own, Dynamic has stood down for a
while, for example while the runtime holds frames to half rate, or, as **Standby / Latency**,
generated frames were getting too old), **Starting**, **Paused**, **Unavailable** (with the reason),
or **Off**. **Needs the updated VectorXR layer** means the running layer predates Frame
Generation.

#### Mode: Interpolate or Extrapolate

| Mode | How it works | Trade-off |
| --- | --- | --- |
| **Interpolate** (default) | Blends generated frames between the previous and the newest real frame. | Fewest artifacts. Each real frame is shown after the generated frames leading up to it, so everything appears one real frame interval later (about 33 ms at 4x, 22 ms at 3x); head rotation is still corrected by the headset. |
| **Extrapolate** | Pushes the newest real frame forward along its motion, like ASW or Smart Smoothing. | No added latency. More edge artifacts on fast motion and in newly revealed areas, and fine near detail depends more on the game's depth (see Game depth). Use it with **NVIDIA hardware** as the motion source; with **Shader**, Interpolate usually looks cleaner. |

Both modes present from Frame Generation's own thread in Direct3D 11, Direct3D 12 and Vulkan
games: a frame every refresh, each written right before its refresh, while the game renders at
its own pace, as it would without Frame Generation. When a real frame's motion is not measured
in time for a refresh, the previous real frame's motion carries it on, so the picture does not
stand still for a refresh and then jump.

#### Game depth

When a game sends depth to the headset, Frame Generation uses it automatically in Direct3D 12
games, in Direct3D 11 games through the Direct3D 11 bridge, and in Vulkan games through the
Vulkan bridge.

If a game stutters, hangs or shows depth artifacts with Frame Generation, turn off **Use game
depth** under the advanced settings of that game's Frame Generation profile (or of the default
profile), then restart the game. Frame Generation then works without depth, and Direct3D 11 and
Vulkan games through the bridges keep their depth to themselves, as before 0.20.1: the bridge
makes no copy of it, and the runtime gets none from them. Direct3D 12 games still send their
depth to the runtime; only Frame Generation leaves it out.

MSFS 2024 only fills the depth it sends while its **Motion reprojection** setting is **Depth**;
with it off, the depth is empty and Frame Generation does without. With depth, head movement is
compensated exactly, so cockpit instruments, panels and text stay still in generated frames
instead of wobbling. Generated frames also show the
cockpit from where your eyes will be when each frame is displayed: they keep moving as they did
between the game's last two frames. Most headset runtimes only correct head rotation between
frames, so without this, near cockpit detail would jump at the game's frame rate whenever your
head moved. Depth also lets generated frames resample nearby content with a sharper (cubic)
filter, so cockpit detail stays crisper. Direct3D 11 games that send depth, such as iRacing,
and Unreal Engine games through UEVR with its **Enable Depth-based Latency Reduction** option
on, have it copied from the game's private depth images into the headset runtime's at each
release, so the runtime gets it as well (about 0.1 to 0.2 ms of the game's GPU time on an
RTX 5090 at headset resolutions). DCS sends no depth, so it uses head rotation only. When a
game supplies useful depth for only one eye, Frame Generation can use it for the other eye too.

Star Citizen currently writes its depth after it has handed the image over for the frame, so the
depth is still empty when the frame ends (CIG plans to fix this). While Frame Generation finds a
Vulkan game's depth empty, the Vulkan bridge checks its depth image about once a second at the
frame's end and again just before the game's next frame. When depth turns up only at the second check, twice in a row, the bridge takes it
from there: each frame then carries the depth of the frame before. Frame Generation checks that
depth against the other eye like any other, and uses it only when it lines the eyes up. The log
says when this starts (**the game writes its depth after its frame's end**) and when it stops
again, as soon as the depth is there at the frame's end. Taking depth this way costs one more
copy of each depth image per frame, and one more depth image of memory per depth swapchain
(about 110 MB for each eye at Star Citizen's 5424x5356). `VECTORXR_VULKAN_BRIDGE_DEPTH=end-frame`
only takes a Vulkan game's depth at the frame's end, and `VECTORXR_VULKAN_BRIDGE_DEPTH=private`
keeps every Vulkan game's depth to itself, out of the frames Frame Generation and the runtime get.


The bridge keeps a Direct3D 11 game's depth to itself, as before, when it cannot copy it: depth
images with more than one sample, or a runtime that does not make its depth images depth
targets. The log says so for each such depth swapchain, and the game's depth then reaches
neither Frame Generation nor the runtime. `VECTORXR_D3D11_BRIDGE_DEPTH=private` keeps every
Direct3D 11 game's depth to itself, if copying it ever causes a problem in a game. While the
bridge copies a game's depth, it turns the game's Direct3D 11 multithread protection on (if the
game has not), so no other thread of the game's renders in the middle of a copy.

Depth whose rectangle lies outside its depth image, as UEVR sends with an upscaler or a screen
percentage that makes its depth image smaller than its color image, is left out of the frame for
both eyes, in every kind of game: some runtimes (PimaxXR, Virtual Desktop) refuse a whole frame
for it. The log says so once a session. The color goes on as before.

Games do not always describe their depth correctly, so Frame Generation first checks it against
the other eye: depth that is right lines the two eyes' images up. It starts using depth once
that check passes, recognizes depth stored the other way round, corrects depth whose scale is
described wrongly (MSFS 2024's is 1.2 times further than it says), and ignores depth that does
not line the eyes up. Where the other eye or the previous frame disproves depth in places, for
example cockpit glass the game wrote to depth over the scenery behind it, those places are
treated as far away, and do not move with your eyes. The log reports each
decision (**Frame Generation checked the game's depth against the other eye**), how much of the
view the depth affects and how much of it the other eye disproved. Each 30-second summary shows
**depthUsed**, the share of real frames generated with depth, **eyeShiftMm**, how far
generated frames moved with your eyes (average/largest, millimeters), **eyeMoveMm**, how far
your eyes moved between real frames on average, and **eyeMissMm**, how far that was from where
they were expected to be (the eyes keeping their movement). **gpuStartMs** and **gpuDoneMs**
(median/largest) say when generation ran on the GPU: its start after the real frame's refresh
began and its end after the first generated frame's refresh began, measured from when the
runtime releases that refresh's frame wait (about two refreshes before it is shown on Pimax).
Generated frames finishing much later than that miss their refresh, and the headset shows the
previous frame again. **skippedGenerated** counts generated frames passed over because they were
made for a refresh already past.

While depth is in use, the On-Screen Display's Frame Generation line ends with **uses depth**,
and the Frame Generation page's session status shows **Using game depth**. The status shows
**Game depth is empty** when the game sends depth but fills it only with its own depth-based
reprojection on (turn that option on), or **Game depth not used** when the depth does not line
the eyes up. The log reports every other case.

#### Still detail

In Extrapolate, motion is only pushed forward where it continues the motion of the previous
pair of real frames. Fine still detail such as instrument faces and text shimmers slightly from
frame to frame under anti-aliasing and upscaling, and motion estimation reads that as motion
that changes every frame; extrapolating it would make still cockpit detail jitter. Steady
motion, including after a real frame arrives late, is extrapolated as before.

#### Frame rate: Dynamic or Fixed

**Dynamic** (default) holds the game at no fixed rate: it runs as fast as it can, and generated
frames fill the refreshes between its frames, as many as each gap needs. When the game holds the
headset's refresh rate on its own, Frame Generation stands by and its frames pass straight
through (the status reads **Standby**). Where Frame Generation cannot present from its own
thread, Dynamic runs as Auto.

**Fixed** holds the game at a set fraction of the headset refresh rate, for even pacing:

| Fixed rate | Game rate (at most) | Example at 90 Hz | Generated frames between real frames |
| --- | --- | --- | --- |
| **2x** | 1/2 of the headset refresh rate | 45 fps | One |
| **3x** | 1/3 | 30 fps | Two |
| **4x** | 1/4 | 22.5 fps | Three |

The fraction is the most the game is let run. A game that cannot reach it runs at its own rate,
and every refresh is still filled: some real frames then get two or more generated frames, each
made from the newest real frame and placed further ahead, so pacing is less even and artifacts
grow. Lower the game's settings until it holds the rate, or use the next rate up (or Auto) for
even pacing. The On-Screen Display's "game → headset" frame rates show the real ratio.

**Auto** starts at full rate: while the game holds the headset refresh, frames pass straight
through and the status reads **Standby**. When it cannot, Auto steps up to 2x, 3x or 4x, and
steps back down when it can, checking now and then whether a lower rate holds. Output images,
once allocated, are kept for the session, so changing rate never stalls the game.

Auto keeps a rate while the game runs above 80% of it: at 90 Hz, 36 fps at 2x and 24 fps at 3x.
Every refresh still shows a new image there, and stepping up would only hold the game lower. It
steps up once the game stays below that for about a second, so a single hitch does not. A try at a
lower rate ends the same way, and is kept if the game averaged 5% above that limit over its 15
seconds (37.8 fps at 2x). This is for just-in-time writing (`justInTime=1` in the session summaries), which all three graphics
APIs use; otherwise Auto steps from 2x to 3x once more than 30% of the last second's frames took
over 1.25 times their refreshes. For comparing, `VECTORXR_FRAMEGEN_AUTO_FILL_HOLD=0` brings that
rule back everywhere.

With Auto selected, **Lowest rate** chooses where Auto starts. **Off** (default) is as above.
**2x** keeps Frame Generation on: the game is held at half the refresh rate even where it could
hold the full rate, and Auto still steps to 3x or 4x when it needs to. Use it when a game runs
just under the refresh rate and stutters each time Frame Generation stands by. In
`settings.json` it is `"autoLowestRate": "2x"`.

Higher rates rescue very heavy games, but each generated frame moves content further, so
artifacts grow; 4x shows the most. Each generated frame can also need its own set of
headset-resolution output images, so video memory use grows with the rate. The log reports the
estimate.

#### Video memory

Frame Generation keeps the last few real frames to generate from: five where video memory
allows, otherwise three (with quad views always five, of the smaller views the game renders).
These figures are for just-in-time writing (`justInTime=1` in the session summaries), which
Direct3D 12 games and both bridges use; otherwise Frame Generation keeps two real frames and a
set of output images per generated frame, as described under
[Frame rate](#frame-rate-dynamic-or-fixed). Each kept frame costs about 6 bytes per pixel per eye: the image, plus its depth, trust, and
motion at lower resolution. That is about 0.55 GB per kept frame at 6864x6908 per eye, and about
0.1 GB at 3000x3000. The output images generated frames are written into come on top: a swapchain
per eye at the game's resolution, usually with three images of 4 bytes per pixel, so about 1.1 GB
at 6864x6908 per eye and 0.2 GB at 3000x3000. In all, plan for about 3 to 4 GB of video memory at
6864x6908 per eye, and under 1 GB at 3000x3000. Direct3D 11 and Vulkan games (DCS, Star Citizen)
also keep a shared copy of each of the game's swapchain images for the bridge, about as much again
as the output images (the bridge logs it as `twinMiB`): plan for about 4 to 5 GB for them at
6864x6908 per eye. A Direct3D 11 game that sends depth adds a shared copy of each depth image
too: 2 bytes per pixel for 16-bit depth, 4 for the others (iRacing's 6904x3184 16-bit depth:
about 130 MB for three images).

Outside quad views, the log says how many real frames are kept (**Frame Generation keeps the
last 5 real frames to generate from**, or 3 with the reason; quad views sessions always keep five), and the **Frame Generation process video memory** lines
report the game process's video memory use and budget, and how much of it Frame Generation's
working images and output images take.

#### Frame Generation settings

![Frame Generation custom profile with NVIDIA hardware motion and the Shader fallback](screenshots/framegen-profiles.jpg)

Every setting below applies live after **Save Changes**. Only turning Frame Generation on
needs a game restart; turning it off applies at once.

- **Mode** (**Interpolate**, default, or **Extrapolate**). See
  [Mode](#mode-interpolate-or-extrapolate).
- **Frame rate** (**Dynamic**, default, or **Fixed** at **Auto**, **2x**, **3x**, or **4x**). See
  [Frame rate](#frame-rate-dynamic-or-fixed). In `settings.json` both are `frameMultiplier`:
  `dynamic`, `auto`, `2x`, `3x`, or `4x`.
- **Motion source**: **Shader** (default) measures motion by block matching on the GPU's
  shader cores, on any GPU. **NVIDIA hardware** uses the optical flow accelerator of supported
  NVIDIA RTX GPUs. It is available with **Interpolate**, including **Dynamic**, and with
  **Extrapolate**. In `settings.json`, set `"motionEstimation": "hardware"` in a profile's
  settings to request it. Non-NVIDIA GPUs use Shader. When the accelerator is unavailable,
  Shader is used and the log says why. The page checks every graphics card in the PC with
  NVIDIA's driver and greys out **NVIDIA hardware**, with each card's reason, when none has it.
  With **Performance** flow quality, hardware flow uses the accelerator's fastest preset,
  which is less accurate on repeating patterns.
- **Fall back to Shader when hardware flow can't keep up** (on by default) appears under
  **Motion source** while **Mode** is **Interpolate** and **Motion source** is **NVIDIA
  hardware**, at any frame rate. On, Interpolate switches to Shader when hardware results
  repeatedly arrive late or take too long, and retries hardware after a minute, then less often.
  When hardware flow takes far too long for the image size, it stays on Shader until the game
  renders a smaller image. Off keeps hardware flow while the
  accelerator is available, for comparing hardware behavior; unavailable hardware still uses
  Shader. In a profile's settings it is `interpolateFlow`: `auto` (on) or `hardware` (off).
  Extrapolate uses the Motion source directly. The OSD shows the motion source actually in use.
- **Advanced** (collapsed by default):
  - **Flow quality** sets the resolution motion is measured at: **Performance** (1/16 of the eye
    image), **Balanced** (1/8, default), or **Quality** (1/4). Higher quality tracks small and
    thin objects better and costs more GPU time.
  - **Artifact suppression** (0–100, default 10): higher values fall back to the real image
    sooner where motion is uncertain. You get fewer warping artifacts and more local judder.
  - **Motion limit** (2–25% of view width, default 10%) is the farthest a generated frame may
    move image content. Motion beyond it falls back to the real image.
  - **Reset advanced settings** returns them all to their defaults.
- **Diagnostic view** applies to every Frame Generation session: **Off**, **Motion flow**
  (color-coded motion overlay on generated frames), **Confidence** (generated frames painted
  red where generation fell back to the real image), or **Generated-frame tint** (a faint tint
  on generated frames, so you can confirm they are being shown). The views are for testing:
  in play they look like glitches, so set it back to **Off** afterwards. The VectorXR log names
  the view at the start of each Frame Generation session.
- **A/B toggle** is an optional binding that switches generated frames off and on live. It only
  works in sessions that started with Frame Generation on. It takes several bindings, one for
  each device you fly with; any one of them acts.

The Default Profile and each custom profile have their own Mode, Frame rate, Motion source, and
Advanced settings. The first enabled custom profile that matches the running game wins.

#### How Frame Generation works with other features

- **Turbo:** Turbo and Frame Generation have opposite pacing goals. In a session where Frame
  Generation runs, Turbo stays off and its status reads **Paused for Frame Generation**. Your
  Turbo profiles are not changed. The Turbo and Frame Generation pages show a notice when an
  application has both turned on; it never blocks saving.
- **Quadviews:** works with VectorXR's synthesized quad views and with Varjo-native quad views,
  because generation runs on the final images sent to the headset. On Varjo headsets, **Foveate
  Sharpness** is off in Direct3D 11 games such as DCS while Frame Generation is on.
- **Graphics APIs:** Direct3D 11, Direct3D 12, and Vulkan.
- **On-Screen Display:** in games where Frame Generation is on, both layouts show its state
  beside the FPS value (**FG ON** with the frames per second the headset shows, or **FG STBY**,
  **FG WAIT**, **FG PAUSED**, **FG OFF**, or **FG N/A**), the expanded layout has a Frame
  Generation row, and the compact
  layout an optional one-line status. See [On-Screen Display](#on-screen-display).
- **Runtime smoothing:** SteamVR Motion Smoothing, Pimax Smart Smoothing, Virtual Desktop SSW,
  and Meta ASW fight the pacing. Turn them off for games that use Frame Generation.
- **Runtime frame rate:** keep the headset at its full refresh rate. Do not halve the frame rate
  with Pimax Play's **Lock Frame Rate to Half Refresh Rate** or a frame limit in SteamVR's
  **Throttling Behavior**; Frame Generation lowers the game's rate itself.

#### When generated frames get too old

With a fixed rate or Auto, Frame Generation checks how old each real frame is when it is first
shown. When more than a fifth of them are over the limit for two seconds, it passes the game's
own frames through and the status reads **Standby / Latency**. The limit is 120 ms, or longer
where the rate itself puts real frames further apart, such as 4x. Dynamic and quad views sessions
have no such limit.

It starts again within a second or two once the game runs well above the rate it had. In a scene
that stays as heavy, it tries again after 10 seconds, and waits twice as long after each try that
does not last, up to 160 seconds. Turning Frame Generation off and on with the A/B toggle, or
changing its frame rate, tries again at once. If it keeps happening, lower the game's settings or
render resolution.

#### When the runtime holds frames to half rate

Runtime smoothing holds a game's frames to half the headset's refresh rate (or to a third or a
quarter of it) and fills the refreshes in between itself. When the runtime does that to the
frames Frame Generation presents, VectorXR reports it after about 4 seconds of it:

- The line under the On-Screen Display's Frame Generation row (expanded layout) reads **Runtime
  holds frames to half rate: check its smoothing**, and the app's live status ends with **the
  runtime holds frames to half rate: check its smoothing**.
- The log says so once per session, with what it measured and the settings that can do this:
  **Frame Generation: the runtime held Frame Generation's frames to every other refresh at 90 Hz
  for 4 s (its frame waits blocked). Settings that can do this: ...**.
- With **Dynamic**, Frame Generation stands down while it lasts (**Frame Generation (dynamic)
  stands down: the runtime holds frames to half rate**): frames pass straight through, as without
  Frame Generation, and it tries again after a hold, 10 seconds at first and longer after each
  stand-down. While the message stands, a try ends within about a second if the runtime still
  holds the frames to half rate.
- With **Auto**, Frame Generation goes back to full rate the same way (**Frame Generation
  automatic multiplier 4x -> full rate: the runtime holds frames to half rate**) and tries again
  after the same kind of hold. A runtime that reports the halved frame period (the log line above
  then names it) is the exception: Auto times the game's frames by that period and keeps a rate
  that fits it. After you turn the smoothing off, Auto waits out its hold; switching Frame
  Generation off and on with the **A/B toggle** tries again at once.
- Each 30-second summary counts the waits on Frame Generation's own thread that the runtime held
  back, as **runtimeHalved** (held back/measured), followed by **(halving)** while it lasts.

VectorXR measures that the frames are held, not which setting holds them. Check every setting
below that your runtime and your headset's own software have:

- **SteamVR:** **Motion Smoothing** off under **Settings > Video**. Under **Settings > Video >
  Per-Application Video Settings**, for the game, **Motion Smoothing** at **Disabled** (or at
  **Use global setting** with the global one off) and **Throttling Behavior** at **Auto**.
- **Pimax Play:** under **Device settings**, on the **Frame rate** card, **Smart Smoothing** and
  **Lock Frame Rate to Half Refresh Rate** off.
- **Virtual Desktop:** **SSW** off.
- **Meta:** **ASW** off.

SteamVR can show Motion Smoothing as **Not Supported**. That is SteamVR saying the graphics card
or its driver lacks the asynchronous reprojection its smoothing needs; it says nothing about the
headset's own software. Smoothing there, such as Pimax Play's **Smart Smoothing** or **Lock Frame
Rate to Half Refresh Rate**, still needs to be off.

A game running below the headset's refresh rate is not, by itself, the runtime halving its frame
rate. SteamVR with Pimax's own SteamVR driver, for example, then reports a longer frame period to
the game,
in whole refreshes, and releases its frame waits at once; VectorXR does not count that as
halving.

Turn off the smoothing and check that the runtime runs at full refresh. The message clears once
the runtime gives frames every refresh again: within a few seconds while Frame Generation
presents them, and with **Dynamic** standing by or **Auto** at full rate, the next time it
engages, or sooner once the game's own frames show the runtime giving them every refresh.

#### Current limits

- Frame Generation does not use game motion vectors yet; motion is estimated from color
  images, with the game's depth (Direct3D 12, and Direct3D 11 and Vulkan through the bridges) used to remove head
  movement and sharpen nearby detail.
- There is no HUD masking yet. Text, HUDs, and gauges baked into the 3D image can shimmer on
  generated frames.
- Fast motion and newly revealed areas can warp, more so with Extrapolate. Raise **Artifact
  suppression** or lower **Motion limit** to trade warping for local judder.
- The game needs enough GPU headroom to hold its multiplier's rate (half rate at 2x) plus the
  Frame Generation work. On an RTX 5090 at a Pimax Crystal Super's 6240x6280 per eye, 4x
  Extrapolate on Direct3D 12 takes about 3.1 ms per real frame at Balanced flow quality and
  3.8 ms at Quality, for both eyes; slower GPUs and Direct3D 11 and Vulkan take more.
- Higher fixed rates show more artifacts, most at 4x, and can add headset-resolution output
  images to video memory.
- Only the first projection layer is generated; other layers, such as menus drawn as quads,
  repeat unchanged. Generated frames keep the real frame's depth for the runtime.
- On SteamVR with Pimax's own SteamVR driver, the On-Screen Display can lag behind head turns
  or show a double image on generated frames. Hide the panel with its binding (**Ctrl+Alt+F10**
  by default) if it gets in the way.

### Frame Generation FAQ

**Why does the game run at 45 fps or lower?**

With a **Fixed** frame rate that is expected: Frame Generation holds the game at a fraction of
the headset refresh rate and fills in the frames between: 45, 30, or 22.5 fps on a 90 Hz headset
at 2x, 3x, or 4x. A game below that rate runs at its own rate, with more generated frames per
real one. With **Dynamic**, the game runs as fast as it can. Judge the image in the
headset, not the game's own FPS counter; the On-Screen Display shows the frames per second the
headset gets beside **FG ON**.

**Which frame rate should I use?**

Start with Dynamic. If the game's pacing is uneven, try a Fixed rate: Auto, or the lowest of 2x,
3x, or 4x the game can hold. Each step up adds artifacts, and 4x shows the most.

**I saved, but nothing changed in the running game. Why?**

Turning Frame Generation on takes effect at the next launch. Restart the game, and
confirm the enabled profile targets the running executable. Other settings apply live.

**Why does the A/B toggle do nothing?**

The toggle only works in sessions that started with Frame Generation on for that game. Turn it
on, save, restart the game, then use the binding.

**Should I use Interpolate or Extrapolate?**

Interpolate has the fewest artifacts and adds about one real frame interval of latency;
Extrapolate adds none and has more artifacts, and looks best with **NVIDIA hardware** as the
motion source. On an NVIDIA RTX GPU, Interpolate can use NVIDIA hardware too, with an automatic
fallback to Shader.

**Why do HUDs, gauges, and text shimmer?**

HUD masking is not available yet, so text and gauges in the 3D image can wobble on generated
frames. Raising Artifact suppression under Advanced can help.

**Can I use Turbo with Frame Generation?**

Not in the same session. Frame Generation takes over frame pacing, so Turbo stays off wherever
Frame Generation runs. Turbo still works for games without Frame Generation. If Turbo alone
gets a game close to the refresh rate, compare it with Frame Generation before choosing: 2x
holds the game at half the refresh rate, so it trades real frames for generated ones.

**Do I need to turn off Motion Smoothing or ASW?**

Yes. Runtime smoothing (SteamVR Motion Smoothing, Pimax Smart Smoothing, Virtual Desktop SSW,
Meta ASW) fights Frame Generation's pacing. Also keep the runtime at full refresh: do not halve
the frame rate with Pimax Play's **Lock Frame Rate to Half Refresh Rate** or a frame limit in
SteamVR's **Throttling Behavior**. Check both the runtime and the headset's own software: SteamVR
showing Motion Smoothing as **Not Supported** says nothing about Pimax Play's settings, for
example. When the runtime holds Frame Generation's frames to half rate anyway, the On-Screen
Display and the log say so (see
[When the runtime holds frames to half rate](#when-the-runtime-holds-frames-to-half-rate)).

**How much video memory does it need?**

About 0.55 GB per kept real frame at 6864x6908 per eye and 0.1 GB at 3000x3000, three to five of
them, plus its output images: about 3 to 4 GB in all at 6864x6908 per eye, and about 4 to 5 GB
for Direct3D 11 and Vulkan games, whose bridge keeps a shared copy of the game's images. See
[Video memory](#video-memory).

### Performance Crop

Performance Crop trims the edges of each eye's view that you rarely look at and asks the game to
render a smaller image to match. It reduces the field of view and pixel budget requested from the
game. Performance gains depend on the game honoring OpenXR's recommended view size and on the game
being GPU-bound.

How it works: VectorXR narrows each eye's projection in `xrLocateViews` and lowers the recommended
image size from `xrEnumerateViewConfigurationViews` by the same share. VectorXR never changes the
size of the images the game creates, so it works across Direct3D 11, Direct3D 12, and Vulkan.

**Settings** (per application, on the **Performance Crop** page):

- **Top** and **Bottom**: the share of each eye's image cut from the top and bottom edges (0–40%).
- **Outer edges**: the left eye's left edge and the right eye's right edge, toward the sides of the headset.
- **Nose side** (Advanced): the inner edge of each eye. Both eyes see this area, so trim carefully.
- **Link top and bottom** moves Top and Bottom together.
- Presets: **Mild**, **Cockpit**, and **Sim Racing**.

**Restart required for the crop edges.** VectorXR latches the cropped FOV when the game first queries
its view sizes and keeps it for the session so the narrower view always matches the swapchains the
game created. Changes saved while a game runs show as **Restart the game to apply** in the running-games
status.

**With VectorXR Quadviews.** In Direct3D 11 and Direct3D 12 games where VectorXR synthesizes and
composes quad views, the crop applies to the peripheral eyes while keeping the focus views inside the
cropped boundary; composition, Frame Generation, and their video memory all follow the smaller cropped
size.

**Beside Quad-Views-Foveated.** The crop stays off in games that layer works on when it is above VectorXR
in the layer order, or when its settings change the field of view, so two field-of-view changes never add
up. Version 1.x works on Direct3D 11 games only; 2.0 also works on Direct3D 12 and Vulkan games.

**Fill the cropped area** (optional, per profile, applies live). Instead of black borders, VectorXR
can composite a fill layer around the cropped opening:

- **Picture**: **Helmet**, **Visor**, **Racing halo**, **Plain color**, or **Your own picture** (PNG).
- **Tint**, **Opacity**, **Brightness**, **Edge softness**, and **Corner rounding** (0 = cropped
  rectangle, 100 = oval visor opening), plus **Fit** (**Stretch**, **Cover**, **Contain**) for custom PNGs.
- Works across Direct3D 11, Direct3D 12, and Vulkan, aligns with Depth convergence, and carries onto
  every generated frame when Frame Generation is active. It is excluded from screenshots and the
  stabilized mirror window.

In `settings.json`, `modules.crop` holds `enabled`, `defaults`, and `profiles` (`top`, `bottom`,
`outer`, `inner`, and the optional fill fields).

### Sharpening & Color

Sharpening & Color sharpens the game's image and adjusts brightness, contrast, saturation, and RGB
color balance per game before the frame reaches the headset.

**Settings** (per application, on the **Sharpening & Color** page; each runs from 0 to 100):

- **Sharpness**: contrast-adaptive sharpening (CAS), 0 off to 100 strongest (30–50 is a good starting point).
- **Brightness**, **Contrast**, **Saturation**, and **Red / Green / Blue** color balance: 50 is neutral.

With every slider at its neutral value, nothing runs and no extra GPU resources are allocated.

**Applies live without restarting.** Save while a game is running and the next frames reflect the new
values immediately.

**Works with**

- **Direct3D 11 and Direct3D 12** games (non-multisampled primary projection views). Vulkan games are
  not yet supported and pass through untouched.
- **Frame Generation:** applied *before* Frame Generation captures the frame (and inline when Frame
  Generation composes Quadviews), so real and generated frames match identically whether Frame
  Generation is generating, paused, or standing by.
- **Depth, Pivot, Quadviews, Performance Crop, Turbo, and Screenshots:** screenshots save the processed
  image, while the On-Screen Display and other overlays remain unaffected.

In `settings.json`, `modules.image` holds `enabled`, `defaults`, and `profiles` (`sharpness`,
`brightness`, `contrast`, `saturation`, `gainRed`, `gainGreen`, and `gainBlue`).

## On-Screen Display

![On-Screen Display page showing the Expanded layout in the Legible preview](screenshots/osd.jpg)

The **On-Screen Display** page adds a head-following information panel inside Direct3D 11,
Direct3D 12, and Vulkan OpenXR applications. It works with stereo and Quadviews submissions
and is off by default. VectorXR must be registered and loaded by the application; relaunch
the application after updating the layer DLL.

**OSD Language** chooses the headset panel's language independently of the desktop app.
**Same as app** follows the language chosen in **Settings > General > Language**; choose a
specific language to keep the OSD in that language instead. It offers the same 11 languages.
Save Changes applies the OSD choice during play. Changing the app language also updates a
saved OSD that follows the app. In `settings.json`, `core.osd.language` is `"app"` to follow the
app or a language code for an explicit choice; the app saves its current language in
`core.osd.appLanguage`. VectorXR 0.19 and older layers ignore these settings and draw in English.

1. Open **On-Screen Display** and switch **OSD Off** to **OSD On**.
2. Pick a starting point under **Presets** at the bottom of the page: **Expanded**,
   **Performance**, or **Minimal**.
3. Choose **Compact** or **Expanded** above the preview to edit that layout. The layout the
   panel opens in each session is marked **Starting layout**; while editing the other one,
   **Start in Compact** or **Start in Expanded** makes it the starting layout.
4. With **Placement** selected, drag the panel in the preview or use the **Horizontal** and
   **Vertical** sliders. Positive horizontal angles move right; positive vertical angles move
   up. **Center in view** returns it to the middle.
5. Choose contents, size, opacity, refresh rate, accent, and viewing distance, then
   **Save Changes**.
6. In the game, press **Ctrl+Alt+F10** to show or hide the display and **Ctrl+Alt+F11** to
   switch between the compact and expanded layouts. Both bindings can be reassigned to
   keyboard chords, joystick buttons, or hat directions, with optional sound feedback.

The preview has two views. **Placement** shows the panel's angular size and position in a
100° × 80° reference view; actual headset field of view varies. **Legible** enlarges the
panel with sample values so you can check its contents, at one shared scale for both layouts.
**Pop out** opens a resizable preview window that stays above the desktop app and reflects
unsaved changes. Dragging the panel there also updates the position controls. Closing the
window restores the embedded preview; leaving the OSD page closes the pop-out. The **Custom**
accent button selects your custom color and opens or closes its picker.

![Compact OSD layout with its contents and placement controls](screenshots/osd-compact.jpg)

Every setting on this page applies live after Save, including enabling the OSD in an
already running application. Visibility and layout changes made with bindings last for
the current session; the next session uses the saved starting settings. Changing the
automatic visibility option also updates visibility in the current session. The OSD
turns off with the *VectorXR Enabled* master switch, like every Enhancement, and comes
back when the switch is turned on again.

Both layouts keep a fixed header order: VectorXR, application name, OpenXR runtime, and
local clock. Each header item can be turned off, and turning all of them off removes the
header. Choose 12-hour (with AM/PM) or 24-hour time. Long application and runtime names are
truncated within their own fields.

The **Expanded** layout always shows application FPS, average application frame interval,
and P95, and adds selectable rows for the frame-time graph, performance headroom, Turbo,
Frame Generation, Pivot, and active enhancements. Drag these rows or use their up/down arrows
to arrange them. Saved layouts from earlier versions gain rows added since at the end. The
**Compact** layout chooses its **Performance** readout (FPS and average frame time, either
one, or none) and can add performance headroom, Turbo, Frame Generation, and Pivot status rows (Pivot adds a Snap View line
when the application has Snap Views). **Just FPS** clears the compact header and status rows for
the smallest display. Turbo distinguishes **Disabled**, **Enabled / Off**, **Enabled / Waiting**,
active **Async** or **Sequenced**, safety states, and **Paused for Frame Generation**. Active
enhancements include Turbo even when its binding has switched pacing off.

In games where Frame Generation is on, **Frame Generation beside FPS** (on by default, both
layouts) adds a small badge next to the FPS value: **FG ON** over the frames per second the
headset shows, generated frames included, or **FG STBY**, **FG WAIT**, **FG PAUSED**, **FG OFF**,
or **FG N/A**. The Frame Generation row reads, for example, `On / Interpolate / Dynamic` with
`45 → 90 fps / GPU 3.1 ms` on a second line (the game's and the headset's frame rates, and the
GPU time of Frame Generation's motion analysis of the latest real frame: writing each generated
frame comes on top of it, and with NVIDIA optical flow most of it is the hardware's latency), or
**Standby**, **Starting**, **Paused**, or **Unavailable**
with the reason on the second line. While generated frames use the game's depth, the second line
ends with **uses depth**, for example `45 → 90 fps / GPU 3.1 ms / uses depth`; depth that the game
sends but that fails Frame Generation's checks is not noted (see [Game depth](#game-depth)). The
compact row is shorter, such as `Dynamic / 45 → 90 fps`.

The Pivot row starts with **Motion:**. It reads **Active** or **Releasing**, followed by
**Continuous** or **Stepped**, **+ Position** while Position Assist moves you, and the profile
name. Otherwise it reads **Suspended** while an exclusive Snap View holds motion, **Off**, or
**Disabled** when Pivot is turned off. It shows no angle measurements. Applications with Snap
Views add a **Snap:** line: **Off**, **Entering**, **Active**, or **Returning**, with
**Stacked**, **+ Nudge**, the view, and its profile. Without a Snap line, applied nudges show as
**+ Nudge** on the Motion line, and remain reported while their offset is still applied.

Size ranges from **25–150%**. Choose Teal, Copper, Blue, Violet, Rose, or a custom accent
using the color wheel, brightness slider, native color picker, or hex field. Presets
set placement, appearance, header options, and body contents together. To keep a custom
layout, enter a name and click the save icon, then **Save Changes**. Reusing a name updates
that preset. Select a saved preset to load it; **Load** reapplies the selected preset after
edits. The trash icon removes the selected preset; **Save Changes** persists the deletion.
Presets do not change enablement, startup visibility, or bindings, and travel with the
saved configuration rather than becoming application profiles.

Pending changes to Turbo experiments or Quadviews activation, and turning Frame Generation on,
appear as a restart notice in the expanded layout. Other settings retain the live/restart behavior described on
their respective pages; this notice is not an exhaustive list of every restart-sensitive
setting. Settings editing remains in the desktop app.

**What the numbers mean:** the OSD samples the time between application `xrEndFrame`
calls over the last 120 frames. FPS is calculated from the average interval; P95 is
the 95th-percentile interval. Lower, steadier frame times generally indicate smoother
application cadence. FPS and P95 do not measure GPU execution, compositor FPS, or
reprojection. Turbo and Frame Generation can make application cadence differ from the headset
refresh rate; with Frame Generation on, **FG ON** beside FPS shows the frames per second the
headset gets, generated frames included.
Pauses longer than one second reset the history.

**Performance headroom** (on by default in the Expanded layout, off in Compact) compares the
game's CPU time per frame, from its `xrWaitFrame` returning to its `xrEndFrame`, with the
frame budget: the headset's refresh period, or with Frame Generation generating, the game's
own target (45 fps at 90 Hz and 2x). GPU headroom is 100% less the whole GPU's 3D
utilization from Windows' GPU counters, the runtime's compositor and other apps included;
**game** is the game's own share. The CPU time is hidden while the game waits for its next
frame before ending the last (OpenComposite does) or Turbo paces it. **VRAM** is the game's
video memory use against the budget Windows gives it, with Frame Generation's own images.
**CPU-BOUND** or **GPU-BOUND** shows only when it is clear. The row is sampled twice a second,
only while the panel is shown in a layout that has the row.

Panel refresh is independent of frame sampling. The default **5 Hz** redraw rate keeps
the information readable without updating the text every frame; 1–20 Hz is available.
Drawing runs on a background worker. The panel occupies its own composition layer in every
game, so it stays independent of application resolution and foveation. Viewing distance
changes its stereo depth while preserving its apparent size. The panel follows the headset,
not the world, and does not appear in every game's desktop mirror. If a refresh cannot
finish in the current frame, the previous panel image stays on screen until it does.

**Compatibility:** the OSD requires a D3D11, D3D12, or Vulkan session and a runtime-provided sRGB swapchain
format. Both Vulkan OpenXR bindings (`XR_KHR_vulkan_enable` and `enable2`) are supported. OpenGL is not supported. The panel is omitted while the
runtime requests no rendering, on empty submissions, or when the application uses every
available composition layer. The **VR session** area reports availability and errors.
Frame-order or timestamp rejections preserve the OSD for subsequent frames; no failed
frame is submitted twice. If an overlay resource or layer fails, disable and re-enable
the OSD to retry. Logs count transient frame rejections separately from overlay failures.

OSD diagnostics are included in **Export Debug** through the session logs. Normal logging records
initialization, graphics backend, resource configuration, layout/visibility changes, failures and
30-second summaries (plus a final teardown summary). Summaries separate disabled, hidden and
visible periods and include preparation/append CPU elapsed time, application cadence, downstream
submission time, refresh counts, skipped frames, image timeouts and upload deferrals. Debug logging
adds worker rasterization, acquire/wait/release, upload enqueue and image-age timing distributions.
It also records the first raster's four edge strips and transparent guard check on the
raster worker. These describe the source pixels, before runtime composition and lens
correction, and help investigate colored edges. Startup logs identify the compiled layer build.
P95 values are histogram upper estimates (0.05 ms buckets below 10 ms, 2 ms buckets below 120 ms;
overflow uses the observed maximum). These CPU-side measurements do not measure GPU execution
or compositor cost. Compare the same scene/settings/log level across disabled and visible periods;
hiding the OSD keeps monitoring active. No per-frame file logging is added.

The Turbo row adds **Analyzing** while performance collection is active, including when Turbo
is toggled off for a baseline. The current pacing state and experimental indicator remain visible.
Pausing collection queues the complete captured data with its live status cleared, even
if an earlier periodic save is still running. Resuming retains the same capture and
excludes the paused interval. File writes run in the background.

## Capture & Mirror

Open **Capture & Mirror** in the sidebar to select **Screenshots** or **Stabilized Mirror**.

### Screenshots

A screenshot saves each eye's image at the full resolution of the image the game hands to the
headset, as a PNG file of the frame the game rendered. It is the picture before the runtime's lens
correction and reprojection, so it is sharper and larger than a capture of the desktop mirror.

Set it up on the **Screenshots** page:

- **Take Screenshot** is the binding: a keyboard chord or a button on a device. It takes several
  bindings, one for each device you use; any one of them acts. There is no binding by default,
  so screenshots are off until you add one.
- **Eyes to save**: **Both eyes** (two files, ending in `_L` and `_R`), **Left eye** or
  **Right eye**.
- **Screenshot folder**: by default `VectorXR` in your Pictures folder. Each game gets a folder
  of its own inside, named after its program file, and files are named
  `<game>_<date>_<time>_L.png` (for example `DCS_20261110_213005_042_L.png`). **Choose Folder**
  picks another place, **Use Default** goes back, and **Open Folder** shows it in Explorer.

Press the binding in the headset. The image is copied on the GPU and converted and written in
the background, so the game does not stall; a large image takes a second or two to appear in
the folder. When the binding's sound is on, the activate sound plays once the files are saved
and the deactivate sound if the screenshot could not be taken. The VectorXR log names each
file, or says why none was saved. You can press again right away: up to four screenshots are
saved at a time, each with its own files. A press that comes while four are still being
written is not taken; the deactivate sound plays and the log says so.

What is saved:

- Only the part of the image the game submitted for the eye, without the unused area around
  it, and without the VectorXR On-Screen Display or any overlay from another tool.
- With **Quadviews**, the complete image for each eye: the focus area over the surrounding
  view. Where VectorXR composes the quad views that is the image it composed. Where the
  runtime composes them itself (Varjo), or Frame Generation does, VectorXR draws the focus
  view over the surrounding view for the screenshot, placed and blended the same way but
  without Quadviews' focus sharpening, at the size Frame Generation composes (or large enough
  to hold the focus view at its own resolution). This works in Direct3D 11 games; in a
  Direct3D 12 game with a runtime's own quad views, the two full-field views are saved
  without the focus views. The log says which.
- With **Frame Generation**, a frame the game rendered, never a generated frame.
- Colors: 8-bit images are saved as they are. HDR-style (16-bit float) and 10-bit images are
  clamped to the displayable range and converted to sRGB. The file is always opaque.

Graphics API support and file sizes

- Direct3D 11 and Direct3D 12 games. Vulkan games are not supported yet; the log says so at
  the start of the session.
- A full-resolution screenshot is large: a 4000 x 4000 eye is about 64 MB in memory while it
  is written and typically 15 to 40 MB on disk.
- The VectorXR switch on the Home tab turns screenshots off with everything else.

In `settings.json` the settings are `core.screenshot`: `bindings` (a list of bindings),
`eyes` (`both`, `left` or `right`) and an optional `folder` (an absolute path).

### Stabilized mirror window

For streaming, recording, and for people in the room watching on a monitor or a television:
a VectorXR window on the desktop that shows one eye of the game with your head's shake
smoothed out. **The picture in the headset is not changed.** Only this window is stabilized.

Why a window of its own: the mirrors people usually capture (SteamVR's VR View, the Meta
Quest Link mirror, Virtual Desktop's, Pimax's and Windows Mixed Reality's) are made by the
headset's software from exactly the image the headset shows, and a game's own desktop
window is drawn by the game from the same head position. Neither can be steadied without
changing what you see in the headset, which is what a negative "prediction dampening" in
other tools does. VectorXR instead takes the image the game hands to the headset and draws
it a second time, re-aimed along a smoothed head direction, into its own window.

Set it up on the **Stabilized Mirror** page. It is off by default
and is turned on per game: the **Default Profile** applies to every game without a custom
profile, and a **custom profile** sets it for the games you assign to it.

- **Smoothing** (0 to 100, default 60): how strongly head shake is smoothed. 0 is a plain
  mirror. Higher values are steadier and trail further behind a fast head turn; a deliberate
  turn is followed more quickly than a shake of the same size.
- **Keep the horizon level**: takes your head's roll out of the picture.
- **Eye to show**: left or right.
- **Margin** (0 to 40 percent, default 15): how far the picture is zoomed in. The margin is
  the room the stabilization has before an edge of the eye's image would show; when a
  movement needs more than the margin has, the picture follows your head instead of showing
  a black edge. With a margin of 0 nothing can be corrected.
- **Aspect ratio** (16:9, 16:10, 4:3, 1:1 or 21:9) and **Picture width**: the window's shape,
  the size it first opens at, and the resolution the picture is drawn at. You can resize the
  window by its edges; it keeps its shape, the picture stays live while you drag and is
  scaled to the window, and the window's size and position are remembered for each game.
  For a sharper picture in a large window, raise **Picture width**.
- **Frame rate limit** (15 to 120, default 60): the most frames a second the window shows.
- **Fill a monitor**: the picture fills the monitor you choose, without a border, instead of
  sitting in a window, and takes that monitor's shape (aspect ratio and width are then not
  used). No monitor is ever chosen for you. It covers whatever is on that monitor, the
  game's own window included, so choose another monitor than the game's unless that is what
  you want. Mouse clicks pass through the picture to whatever is underneath, so a game on
  that monitor still takes its clicks. If the chosen monitor is not connected, the mirror
  opens as a normal window.
- Under **Running games**, use **Show mirror** or **Hide mirror** for the game you want. This changes the current window immediately and keeps the saved profile settings.
- **Show or Hide Mirror Window** is an optional binding that hides and shows the window
  while a game runs. Its sounds play as for other bindings.

In OBS, add a **Window Capture** source and choose the window whose name starts with
`VectorXR Mirror`, followed by the game's program name. If the mirror is on an HDR monitor
and the game is SDR, the recording can look washed out or too bright: tick **Force SDR** in
the Window Capture source's properties. Changes to the settings apply to a running game as
soon as you save.

Good to know:

- The window never takes the keyboard or the mouse from the game: clicking it does not
  activate it. Closing it hides it. Use **Show mirror** or the binding to get
  it back. A window that fills a monitor has no close button: use the binding.
- Head rotation is smoothed. Position (bobbing up and down, leaning) is not.
- It shows the image as the headset receives it: with Quadviews, the complete image for the
  eye. Where the runtime or Frame Generation
  composes the quad views itself, the window draws the eye's focus view over its surrounding
  view, placed and blended the same way but without Quadviews' focus sharpening (Direct3D 11
  games; in a Direct3D 12 game with a runtime's own quad views it shows the full-field view
  without the focus view). The On-Screen Display is not in the picture.
- With **Frame Generation**, the window shows the frames the game rendered, not generated
  ones.
- Cost: one small draw at the picture's size for each frame it shows, and two buffers of
  that size in video memory. The mirror skips a frame when its buffers are busy. Creating the
  window's swapchain can briefly hold up the game, including after a change of **Picture width**,
  **Aspect ratio** or monitor.
- **Vulkan games** (Star Citizen, for example): turn the mirror on for the game **before you
  start it**. VectorXR then asks, as the game starts, for the game's graphics device to be
  able to share one image with VectorXR, and the status on the page says to restart the game
  if the mirror was turned on too late. Each frame shown also costs the game one copy of the
  eye's image, and the window shows it one frame later; the copies take video memory of
  about two eye images. With Frame Generation on, a Vulkan game needs neither: the window is
  drawn from the images Frame Generation already shares. Set the environment variable
  `VECTORXR_MIRROR_VULKAN=off` to keep VectorXR from asking a Vulkan game's device for
  anything on the mirror's behalf (the mirror is then unavailable in Vulkan games without
  Frame Generation).
- The window is one more window of the game's process. It is not created unless the mirror
  is on for the game. If a game runs in exclusive full screen, or an anti-cheat objects to
  it, leave the mirror off for that game.

Graphics API support

- The mirror supports Direct3D 11, Direct3D 12, and Vulkan games.
- Multisampled eye images are not shown.
- The VectorXR switch on the Home tab turns the mirror off with everything else.

In `settings.json` the settings are `modules.mirror`: `enabled` (the Default Profile),
`bindings`, `defaults` and `profiles`, each with `smoothing`, `levelHorizon`, `eye`,
`margin`, `aspect`, `width`, `frameRate`, `fillMonitor` and `monitor`.

## OpenXR layer management

![VectorXR OpenXR Layer Manager tab](screenshots/openxr-layer-manager.jpg)

The **OpenXR Layers** tab manages the implicit API layers installed on your system across the
three Windows registry slices (Machine-wide 64-bit, Machine-wide 32-bit, and Per-user, which
64-bit and 32-bit apps share — *Machine-wide 64-bit* is the recommended one for most PCVR). For each layer you can see its name, path, and signature
status, and you can enable, disable, reorder, or remove its registry registration.
Signature verification is optional: Refresh on this page requests it, with a
four-second limit per binary; startup readiness does not wait for verification. Removal asks
for confirmation and does not delete the layer's files from disk.

Machine-wide slices are read-only until you choose **Unlock Admin Writes**, which asks Windows
for administrator approval. When VectorXR itself is running as administrator, machine-wide
slices are already unlocked and changes apply without an extra prompt.

**Provider and order both matter.** When VectorXR provides Quadviews, disable
**Quad-Views-Foveated** so the two layers do not compete. If you intentionally use
Quad-Views-Foveated with VectorXR Pivot instead, keep the VectorXR Quadviews profile off and order
Quad-Views-Foveated **above VectorXR**. Official release builds are signed by **DienerTech LLC**;
local source builds may be unsigned. Signature status is shown after requesting verification.

## Supporters

Open **Supporters** in the sidebar to see the Patreon members credited for helping fund VectorXR, under their Patreon tier and with the name they chose to share, followed by a thank-you to the wider community. Select **Refresh** for the latest published names. Offline, the app can show its last saved list for up to seven days.

## Updates

![VectorXR About tab](screenshots/about.jpg)

The **About** tab shows project info, support links, the latest patch notes, and a **Release
status** panel that checks GitHub for the newest published release. VectorXR does not auto-download
updates — install them manually from
[GitHub Releases](https://github.com/DienerTech/vectorxr/releases/latest).

**Join Discord** on Home and About loads the current DienerTech invitation online. The
button shows a loading state and stays disabled if the invitation is unavailable or the
request fails. Use **Retry** after reconnecting. The optional **VectorXR Updates** role in
Discord's **welcome-and-rules** channel lets you opt into release notifications.

## Disabling or removing VectorXR

VectorXR is designed to be reversible at every level:

- **Pause everything** — turn *VectorXR Enabled* off in Settings to stop all Enhancements and the
  OSD without uninstalling. A game already running with Quadviews keeps its four views, and one
  running with Frame Generation keeps it pacing frames (without generating any), until the game
  restarts; everything else stops at once.
- **Per Enhancement** — toggle any Enhancement off from the sidebar, or turn off its profiles.
- **Take it out of the pipeline** — disable the VectorXR layer from the OpenXR Layers tab.
- **Remove it** — uninstall from Windows to remove the app and unregister the API layer.
