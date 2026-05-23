# GNOME Shell — kierandrewett fork

**Used by:** [kierandrewett/screen-mirror](https://github.com/kierandrewett/screen-mirror)
— a cursor-following projector mirror that drives a shell-side hook
via `Shell.Eval` (which needs this fork's `unsafe-mode` patch).

This is a personal fork of [GNOME Shell](https://gitlab.gnome.org/GNOME/gnome-shell)
that removes a handful of security/permission gates so the shell can be
driven and extended more freely from local code. **Don't run this on a
machine you don't fully trust.** Each gate is in place upstream for a
reason; this fork accepts the trade-off in exchange for unattended
automation.

Base: upstream tag `49.6`.

## Patches in this fork

### 1. `unsafe-mode` enabled at shell startup
*File:* `js/ui/main.js`

`global.context.unsafe_mode = true;` is set at the top of `start()`,
before `_initializeUI()` connects the `notify::unsafe-mode` handler — so
no "System was put in unsafe mode" notification fires. Effect:

- `org.gnome.Shell.Eval(script)` is callable from any session-bus client,
  not just Looking Glass. Things like `global.get_pointer()`,
  `global.display.focus_window`, etc. are readable from a regular script.
- Any other shell code that gates on `global.context.unsafe_mode` runs in
  permissive mode.

Upstream guard reference: `if (!global.context.unsafe_mode)` in
`js/ui/shellDBus.js`, `js/misc/util.js`.

### 2. Extension version validation disabled
*File:* `js/ui/extensionSystem.js`

`ExtensionManager._isOutOfDate()` now hard-returns `false`. Effect:

- Any extension loads regardless of the `shell-version` field in its
  `metadata.json`. Equivalent to setting
  `org.gnome.shell.disable-extension-version-validation = true`
  permanently, but baked in (so it can't be turned back on by config).
- Note this only bypasses the in-shell *version* check. The extension
  still has to be enabled (`gnome-extensions enable <uuid>`) and live in
  one of the standard search paths.

### 3. Access portal auto-grants every request
*File:* `js/ui/accessDialog.js`

`AccessDialogDBus.AccessDialogAsync` no longer constructs a modal
dialog; it returns `(0, {})` immediately (response = OK, no choice
results). The `DBusSenderChecker` is kept so only the legitimate
xdg-desktop-portal-gnome frontend and the GNOME RemoteDesktop handover
can drive it — random session apps still can't call this directly.

This implements `org.freedesktop.impl.portal.Access`, the generic portal
backend used for "Allow / Deny" prompts. Effect:

- Any portal Access request surfaced through gnome-shell auto-grants.
- **Note: this does not cover the xdg-desktop-portal ScreenCast source
  picker.** That dialog lives in `xdg-desktop-portal-gnome` (separate
  repo). Direct `org.gnome.Mutter.ScreenCast` clients are already
  unattended (no UI, no portal involvement) — see the `screen-mirror`
  consumer for an example.

### 4. Version string branded `49.6+kdr`
*File:* `meson.build`

`project()` version is bumped from `49.6` to `49.6+kdr`. This makes the
fork visibly identifiable everywhere PACKAGE_VERSION shows up:

- `gnome-shell --version` → `GNOME Shell 49.6+kdr`
- `org.gnome.Shell.ShellVersion` D-Bus property → `49.6+kdr`
- Settings → About → GNOME Version → `49.6+kdr`

`PACKAGE_VERSION.split('.')[0]` still returns `"49"`, so any code that
extracts the major version (e.g. extension downloader URLs) keeps
working. Extension version validation is bypassed anyway (patch 2), so
the `+kdr` suffix doesn't disqualify any extensions.

## Building / installing

The accompanying RPM build (`fork-build/` in the consumer repo) applies
these as patches on the Fedora `gnome-shell` SRPM and produces an
installable `.rpm`. Recovery if a build breaks the session: drop to a
TTY (`Ctrl+Alt+F3`), `sudo dnf downgrade gnome-shell`, log back in.

[conduct]: https://conduct.gnome.org/

## Supported versions

Upstream gnome-shell only supports the most recent stable release series,
the previous stable release series, and the current development release
series. Any older stable release series are no longer supported, although
they may still receive backported security updates in long-term support
distributions. Such support is up to the distributions, though.

Please refer to the [schedule] to see when a new version will be released.

[schedule]: https://release.gnome.org/calendar

## Reporting bugs

Bugs should be reported to the [issue tracking system][bug-tracker].

The [GNOME handbook][bug-handbook] has useful information for creating
effective issue reports.

If you are using extensions, please confirm that an issue still happens
without extensions. To properly disable extensions, you can use the
[extensions-app] and then restart your session. Disabling extensions
without a restart is not sufficient to rule out extensions as the
cause of a bug. If an issue can only be reproduced with a certain
extension, please file an issue report against that extension first.

Please note that the issue tracker is meant to be used for
actionable issues only.

For support questions, feedback on changes or general discussions,
you can use:

 - the [#gnome-shell matrix room][matrix-room]
 - the `Desktop` category or `shell` tag on [GNOME Discourse][discourse]

[bug-tracker]: https://gitlab.gnome.org/GNOME/gnome-shell/issues
[bug-handbook]: https://handbook.gnome.org/issues/reporting.html
[extensions-app]: https://apps.gnome.org/Extensions
[matrix-room]: https://matrix.to/#/#gnome-shell:gnome.org
[discourse]: https://discourse.gnome.org

## Feature requests

gnome-shell is a core component of the GNOME desktop experience.
As such, any changes in behavior or appearance only happen in
accordance with the [GNOME design team][design-team].

For major changes, it is best to start a discussion on [discourse]
and reach out on the [#gnome-design matrix room][design-room],
and only involve the issue tracker once agreement has been reached.

In particular, mockups must be approved by the design team to be
considered for implementation.

For enhancements that are limited in scope and well-defined,
it is acceptable to directly open a feature request.

When in doubt, it is better to ask before opening an issue.

[design-team]: https://gitlab.gnome.org/Teams/Design
[discourse]: https://discourse.gnome.org
[design-room]: https://matrix.to/#/#gnome-design:gnome.org

## Contributing

To contribute, open merge requests at https://gitlab.gnome.org/GNOME/gnome-shell.

It can be useful to first look at the [GNOME handbook][mr-handbook].

If a change likely requires discussion beyond code review, it is probably better to
open an issue first or follow the process for [feature requests](#feature-requests).
Otherwise, creating a separate issue is not required.

The following guidelines will help your change to be successfully merged:

 * Keep the change as small as possible. If you can split it into multiple
   merge requests, please do so.
 * Use multiple commits. This makes it easier to review and helps to diagnose
   bugs in the future.
 * Use clear commit messages following the [conventions][commit-messages].
 * Pay attention to the CI results. Merge requests cannot be merged until the
   CI passes.

There's also a [small guide for newcomers][newcomers-contribution-guide] with
a few more basic tips and tricks.

[mr-handbook]: https://handbook.gnome.org/development/change-submission.html
[commit-messages]: docs/commit-messages.md
[newcomers-contribution-guide]: docs/newcomers-contribution-guide.md

## Documentation

 * [Coding style and conventions for JavaScript][js-style]
 * [Coding style and conventions for C code][c-style]
 * [The GJS Developer Guide][gjs-guide]
 * [Building and Running][building]
 * [Debugging][debugging]

[js-style]: docs/js-coding-style.md
[c-style]: docs/c-coding-style.md
[gjs-guide]: https://gjs.guide
[building]: docs/building-and-running.md
[debugging]: docs/debugging.md

## API Reference

 * [Meta][meta-docs]: Display server and window manager
 * [St][st-docs]: Shell toolkit
 * [Clutter][clutter-docs]: OpenGL based scene graph
 * [Shell][shell-docs]: Non-ui shell objects and utilities
 * See the [mutter page][mutter-docs] for additional documentation

[st-docs]: <https://gnome.pages.gitlab.gnome.org/gnome-shell/st/>
[shell-docs]: <https://gnome.pages.gitlab.gnome.org/gnome-shell/shell/>
[clutter-docs]: <https://mutter.gnome.org/clutter/>
[meta-docs]: <https://mutter.gnome.org/meta/>
[mutter-docs]: <https://mutter.gnome.org>

## License

GNOME Shell is distributed under the terms of the GNU General Public License,
version 2 or later. See the [COPYING][license] file for details.

[license]: COPYING
