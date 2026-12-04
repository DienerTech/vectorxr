# Contributing to VectorXR

VectorXR is open source under the [Mozilla Public License 2.0](LICENSE), owned and developed
by DienerTech LLC. You are free to read, build, fork, and modify the source code under that
license. Open source is not the same as open contribution: DienerTech LLC controls the
project and its direction, and accepts outside contributions only selectively.

## Reporting a problem

Bug reports and feature requests are the most useful contributions. Open an issue on
[GitHub](https://github.com/DienerTech/vectorxr/issues) and attach the logs: in the app,
use **Export Debug** on the Home tab. It saves the logs, settings, and diagnostics as one
.zip file. For a problem you can reproduce, set the log level to Debug in Settings first,
reproduce it, then export. Review the .zip before attaching it to a public issue and remove
anything you do not want published. Say which game, headset, OpenXR runtime, and GPU you
used, and which VectorXR features were on.

Problems with a fork or a modified build belong to that project. See
[TRADEMARKS.md](TRADEMARKS.md).

## Building and testing

[Build From Source](README.md#build-from-source) in the README lists the tools. Then:

```powershell
# OpenXR layer: configure, build, and run its tests (Release)
.\scripts\Build-Layer.ps1 -Configuration Release

# App: model tests and the production frontend build
cd app
npm ci
npm test
npm run build

# App: the Tauri backend
cd src-tauri
cargo test --locked
```

To try a layer build in a game, `.\scripts\Build-And-Install-Layer.ps1 -Configuration Release`
builds it and registers it as the OpenXR layer. Relaunch the game afterwards so it loads the
new DLL. The script asks for administrator rights and turns off any installed VectorXR layer
while your build is registered, since two copies cannot load together. Your build is
unsigned, so don't use it in games with anti-cheat.
`.\scripts\Uninstall-Layer.ps1 -Configuration Release` removes it and turns the installed
layer back on.

## Pull requests

VectorXR does not generally accept outside pull requests. If you would like to contribute
changes (code, documentation, translations, or other assets), open an issue first to discuss
it. A pull request opened without prior agreement may be closed without review.

When a pull request has been agreed:

- Keep it to one change, and say what it fixes or adds and why.
- Say how you tested it: which tests you ran, and which games, headsets, and runtimes you
  tried it on.
- Add or update tests for behavior you change, and keep the existing suites passing.
- Match the style of the code around your change.

Please don't paste code or other changes you want included into an issue or a Discord
message. Open an agreed pull request so authorship, review, and licensing are tracked
cleanly.

## Licensing your contribution

All contributions (code, documentation, translations, artwork, configurations, and tests)
are accepted only under the [DienerTech LLC Individual Contributor License Agreement](CLA.md)
(CLA). To accept it, put this line in your first pull request's description:

> I agree to the DienerTech LLC Individual Contributor License Agreement, version 1.0.

You accept it once, and it covers every contribution you submit to VectorXR, past and
future, until you end it for future contributions.

What the CLA says, in short:

- **You keep your copyright in your own original work.** You can reuse your own work
  elsewhere.
- **DienerTech LLC gets broad license rights** under the CLA to use, modify, distribute,
  and sublicense your original contribution under any terms, including MPL-2.0, other
  open-source licenses, and commercial or proprietary licenses.
- **No project ownership or obligations.** Contributing gives you no ownership of VectorXR,
  no right to direct its development, and no rights in DienerTech LLC's trademarks (see
  [TRADEMARKS.md](TRADEMARKS.md)). DienerTech LLC has no obligation to accept, use,
  maintain, or publish your contribution, or to release future versions under any particular
  license.
- **The work is yours to give.** If your employer or another organization has rights in what
  you write, or you are contributing on its behalf, you need its written permission covering
  the full rights granted in the CLA (including commercial licensing) or a separate
  agreement with DienerTech LLC first.
- **Disclose third-party material.** If any part of your change comes from somewhere else,
  say so in the pull request and give its source, license, and any known restrictions.
- **AI tools are fine; you answer for the result.** Review and understand everything you
  submit. If an AI tool generated material beyond routine code completion, disclose it and
  name the tool used (for example, with an `Assisted-by: <tool>` line in the commit message
  or pull request description).

Questions about the CLA: [legal@diener.tech](mailto:legal@diener.tech).
