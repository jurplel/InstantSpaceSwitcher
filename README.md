# InstantSpaceSwitcher

Native instant workspace switching on macOS. No more waiting for animations.

This is a fork of [jurplel/InstantSpaceSwitcher](https://github.com/jurplel/InstantSpaceSwitcher),
which does the hard part. It is based on its November 2026 code (3.1 and later fixes) and adds:

- **Following apps across Spaces:** Cmd-Tab, Dock clicks and window switchers such as
  AltTab go to the app's Space without the animation. Off by default.
- **Shortcuts that keep working** while a password field or a terminal's secure keyboard
  entry has the keyboard.
- **No lost switches after Mission Control:** a swipe or shortcut made while it is closing
  happens as soon as macOS accepts it.
- **Several displays:** following an app switches the display its window is on, and the
  last Space is remembered per display.
- **Animation speed** works on macOS 27.

Tested on macOS 27.3.1, with a MacBook and one external display. Older versions and Stage
Manager are untested. Most of the changes were written with Claude.

https://github.com/user-attachments/assets/037422c9-3fb7-41cd-8da7-58d28c4c8eff

## Features

- Does not require disabling SIP
- Uses native macOS spaces
- Free
- Optional: follow apps across Spaces instantly (Cmd-Tab, Dock clicks) --
  enable "Follow apps across Spaces" in settings. While on, ISS turns off the
  Dock's own animated Space switching (`workspaces-auto-swoosh`) and restores
  it when disabled. Works best with "Automatically rearrange Spaces based on
  most recent use" turned off in Mission Control settings.

A simple CLI is provided (`InstantSpaceSwitcher.app/Contents/MacOS/ISSCli --help`)


## Installation

There are no prebuilt downloads of this fork. Homebrew and the original project's releases
install the original app.

### Build from source

```sh
git clone https://github.com/khokho/InstantSpaceSwitcher
cd InstantSpaceSwitcher
./dist/build.sh
ditto build/InstantSpaceSwitcher.app /Applications/InstantSpaceSwitcher.app
open /Applications/InstantSpaceSwitcher.app
```

This needs Xcode. The app has the same name and identifier as the original, so quit and
remove that one first; its settings carry over.

Builds are signed ad hoc by default, so macOS asks for the Accessibility
permission again after every rebuild. To keep it, sign with a certificate, such
as the free one from Xcode → Settings → Accounts → Manage Certificates:

```sh
ISS_SIGN_IDENTITY="Apple Development" ./dist/build.sh
```

### Troubleshooting / First time startup

1. When opening the app the first time you are likely to run into any of the following warnings:

> "Apple could not verify InstantSpaceSwitcher.app is free of malware"

> "App is damaged and can’t be opened"

> "App can't be opened because the developer cannot be verified"

Please follow the instructions [here](https://wiki.hacks.guide/wiki/Open_unsigned_applications_on_macOS_Sequoia_and_newer) for instructions on how to allow the app to run[^1].

2. Afterward you will get a warning that InstantSpaceSwitcher wants to use accessibility features. You have to allow this in System Settings → Privacy & Security, under Accessibility, or on macOS 27.3 and later under System & App Protection Override.

3. Then open the app from the Applications folder and the configuration window should appear.

## Background

From the original project:

When I first bought a high refresh rate monitor, around ~2018, I could tell that the space switching animation was longer because it had scaled with the refresh rate. Because of this, I eventually stopped using spaces altogether, and have been looking for a solution ever since. 

The workaround in this project is to create a synthetic trackpad gesture with an artificially high velocity. This effectively skips the animation.

If you work at Apple, and your team owns the space switching animation, please fix this long-standing bug[^2] (and let us disable the animation natively, please).

[^1]: This happens because the app is not signed, which requires a costly Apple Developer account
[^2]: And I know for a fact there is a rdar for this

