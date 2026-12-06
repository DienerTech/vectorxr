# VectorXR Trademark Policy

VectorXR™ and the VectorXR logo are trademarks of DienerTech LLC. A US trademark application
for VECTORXR is pending (Serial No. 50172617).

VectorXR's source code is free under the [Mozilla Public License 2.0](LICENSE). That license
covers the source code; it does not grant trademark rights in the name or logo (MPL-2.0
section 2.3). This policy says how you can use them.

The name tells people who made the build they are running. That matters more than usual
here. When its OpenXR API layer is enabled, VectorXR can load into OpenXR games on your PC,
and players use official builds in games with anti-cheat, where the signature on the DLL
says who stands behind it. Only builds that DienerTech LLC signs and publishes are official
VectorXR releases.

Nothing in this policy limits what MPL-2.0 lets you do with the code, or any use permitted
by applicable law such as fair use and truthful references to the project.

## You don't need to ask to

- **Talk about VectorXR.** Write reviews, guides, videos, comparisons, criticism, forum
  posts, and news. Use the name and logo to show what you are talking about, such as in a
  video thumbnail or a screenshot.
- **Share official public releases.** Link to the [releases page](https://github.com/DienerTech/vectorxr/releases),
  or pass on an official public installer from the releases page exactly as published:
  unmodified, not bundled with anything else, and free of charge. A link is better, because
  it always leads to the latest version.
- **Say your work goes with VectorXR.** Use true descriptions like "a profile pack for
  VectorXR" or "works with VectorXR", as long as nothing suggests that DienerTech LLC
  made or endorses it. Put your own name first and VectorXR after "for" or "with":
  "Night Profiles for VectorXR", not "VectorXR Night Profiles".
- **Build and change it for yourself.** Do what you like with builds you don't
  distribute.
- **Fork it on GitHub** to work on changes or send them back. A development fork can keep
  the repository name.

## Forks and modified builds

Forks are welcome. That's what the license is for. If you distribute a build that differs
from an official release, or one you compiled yourself, give it its own name:

- Choose a name and a logo that aren't confusingly similar to VectorXR. Don't use VectorXR
  or "VXR" in them: "VectorXR Plus", "VectorXR Community Edition", "[Your name] VectorXR"
  and "VXR-Turbo" all need a different name.
- You may say where it came from, in plain text: "based on VectorXR", "a fork of
  VectorXR", or "derived from VectorXR by DienerTech LLC". Don't say it in a way that
  suggests DienerTech LLC made, checked, or supports your build.
- Change the identifiers that carry the name, so your build and VectorXR can't be
  mistaken for each other or collide on the same PC:
  - the OpenXR API layer name (`XR_APILAYER_DIENERTECH_VECTORXR`) and its manifest;
  - the DLL and executable names, and the product name and publisher in their file
    properties;
  - the app identifier, the install folder, the Start menu entry, and the settings
    folder (`%LOCALAPPDATA%\VectorXR`);
  - the app icon and the installer's images;
  - the update check, so it doesn't offer VectorXR releases to your users.
- Don't sign your build with a certificate that names VectorXR or DienerTech, or call it
  "signed" or "official" in a way that borrows ours.
- Point bug reports for your build to your own project, not to VectorXR.

Rebranding does not mean removing copyright notices, license notices, or attribution
required by MPL-2.0 or other applicable licenses.

The rebranding rules above do not apply to clearly labeled unofficial test builds shared in
a VectorXR issue or pull request for development and testing; those may keep the existing
technical identifiers.

## Stores, names, and accounts

Only DienerTech LLC lists VectorXR in a store, including Steam, the Microsoft Store, and Meta
and other headset stores. A fork can have its own store page under its own name. You can say
"based on VectorXR" in its description, but not in its title, its artwork, or its tags.

Package managers such as winget, Scoop, and Chocolatey may list VectorXR under its name, as
long as the package installs the official public installer from the releases page,
unmodified.

Don't use VectorXR in a domain name, a social media or video channel name, a Discord
server name, a GitHub organization, or a package or app name in a way that could look
official. A fan or community space is fine if its name and description say it's
unofficial, like "VectorXR fans (unofficial)".

## The logo

The VectorXR logo and icon files in this repository (`icon-vectorxr-full.png`,
`icon-vectorxr-mark.png`, `app/src/assets/logo.png`, and `app/src-tauri/icons/`) are
copyrighted by DienerTech LLC and are not licensed under MPL-2.0.

Use the logo only to refer to VectorXR itself: to illustrate an article or video, or to
link to the project. Don't change it, and don't use it as or in your own project's logo.
Permission to reproduce and include these files is granted for the official public
redistributions, private builds, development forks, and clearly labeled test builds
permitted by this policy. Ask first for anything else, including merchandise.

## Official builds

Official VectorXR builds are published on the [releases page](https://github.com/DienerTech/vectorxr/releases)
and through other official distribution channels identified by DienerTech LLC (such as store
pages or early-access channels linked from the project). Their installer, app, and OpenXR
layer are code-signed by **DienerTech LLC**. To check a file, open its Properties, go to
Digital Signatures, and verify that the signature is valid and issued to **DienerTech LLC**.
If a build calls itself VectorXR and doesn't carry a valid DienerTech LLC signature, it
isn't official, whatever it says.

## Questions, permission, and reports

To ask for permission, or to report a build or listing that misuses the name, email
[legal@diener.tech](mailto:legal@diener.tech). DienerTech LLC may update this policy; the
current version is always in this repository.
