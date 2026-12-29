# Zigbee Gateway Firmware

This app updates the firmware of the ESP32-S3 or ESP32 Zigbee gateway while the board stays plugged into your Home Assistant
machine. New firmware appears on the normal update card. You press **Install**, and Zigbee pauses for about a minute.

It is experimental, like the gateway itself. The one-minute figure is an estimate.

## Before you start

- The board is a Waveshare ESP32-S3-LCD-1.28, another ESP32-S3 board that meets the
  [minimum requirements](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/HOME-ASSISTANT.md#supported-boards-and-minimum-requirements)
  (among them exactly 16 MB of flash, and a USB-UART bridge whose DTR and RTS lines reset the chip), or an ESP32-DevKitC-V4 with 4 MB of
  flash. The app shows every ESP32-S3 board as the Waveshare one. Of the others only the ESP32-S3-DevKit N16R8 has been tried, updated from a
  Mac with the command line, not yet through Home Assistant. The board already runs firmware from
  [this project](https://github.com/ConorShore/esphazigbeegw). The first installation needs a cable and a computer.
  The app finds out by itself which of the two chips it is, and until then takes it for the first one. It has updated a real ESP32-DevKitC-V4 only from a Mac,
  with its command line ([M17](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/measurements/M17-esp32-update.md)), not yet through Home Assistant,
  and it offers firmware for that board only if a release contains some.
- The board is plugged into the Home Assistant machine and is used by the **Ziggurat Zigbee Server** app through its `device`
  option. A board reached over the network (`network_address`) cannot be updated this way.
- The **Mosquitto broker** app is installed and running, and the MQTT integration uses it. The update card comes to Home Assistant through
  MQTT, and this app gets its login from Home Assistant, which knows only a broker that runs as an app and offers itself as its MQTT service. A broker on
  another machine or in a container of your own does not work with this version.
- You have a recent Home Assistant backup.

## Installing the app

1. Open Settings, Apps, the app store, then the menu, Repositories. Add `https://github.com/ConorShore/esphazigbeegw`.
2. Install **Zigbee Gateway Firmware**. Home Assistant builds the app on your machine, which can take several minutes.
3. On the Configuration tab choose the board under **Gateway board**. It must be the same device as in the Ziggurat app. Save.
4. On the Info tab switch on **Start on boot** and **Watchdog**. The app needs both to recover from an interrupted update.
5. Start the app.
6. Open Settings, Devices & services, MQTT. The device **Zigbee Gateway** is listed there.

The version first reads "not read yet", because reading it would interrupt Zigbee. Press **Read version from board** when a short
pause suits you, or leave it: installing an update works without it, and the app also reads the version at a start at which Zigbee is not
running yet.

The gateway's firmware is on its own device page, not on the page of the coordinator in Zigbee Home Automation (ZHA).

### Options

| Option | Meaning | Default |
|---|---|---|
| Gateway board (`device`) | The serial device of the board. The app gets access to this device only | none, you must choose |
| Zigbee app (`zigbee_app`) | The app that is stopped during an update | Ziggurat Zigbee Server |
| Release list (`feed_url`) | Where new firmware comes from. Firmware from this address is installed on your board: enter only a repository you trust | this project |
| Offer test versions (`include_prereleases`) | Also offer pre-releases | off |
| Hours between checks (`check_hours`) | 1 to 168 | 6 |

## Updating

1. The card **Firmware** shows a new version, a short summary and a link to the release page. Read the page.
2. Press **Install**. The app first downloads and checks the file. If something is wrong with it, nothing is stopped or changed.
3. Zigbee pauses for about a minute. During this time your Zigbee devices are unavailable and do not react.
4. The app checks the new firmware. If it does not work, the app puts the old one back.
5. The result appears in the card's summary and in **Update status**.

**Do not start an update while a Zigbee device is itself being updated.** That update would be interrupted, and you would have to start it again.

Leave the board plugged in and Home Assistant running until the status shows a result. If the power fails all the same, the old or the new firmware
starts when it returns, and the app finishes its checks.

If the app or the machine is told to stop during the check of a new firmware that turns out faulty, the app still puts the old one back, within two
minutes. On an ESP32-DevKitC-V4 whose connection works only at the lowest speed (115200 baud), this is enough for firmware of up to about 770 kB.
With a larger one, or if several speeds fail first, the app puts the old firmware back when it starts again, and Zigbee may not work until then.

The new firmware is written next to the old one, not over it. That is why the app can go back. Before it writes, the app checks the firmware that runs in the
same way as a new one. If that firmware is faulty and the other one on the board works, the faulty one is overwritten and the working one is kept. Before the app takes any
firmware for faulty, it restarts the board and checks once more. Only a new firmware that reports a crash is given up at once, if the old one had passed. If the check of the running firmware gives no result, because the connection breaks again or the
answers come too slowly, the app ends the job and writes nothing. It never changes the board's boot
loader or its flash layout; if it finds either changed after an update, it writes back what was there before.

### Who can start an update

- Administrators, with the card's Install button.
- Anyone who can log in to your MQTT broker.
- Users who are not administrators can press the buttons listed below, as far as they are enabled. Three buttons are therefore disabled at first.

None of them can choose what is installed: only the release the card offers, after it has passed the checks.

### What the checks do and do not protect against

The checks find files that are damaged, incomplete or meant for other hardware, including the other kind of board that this app updates. They do not protect against someone who has taken over
the GitHub account that publishes the releases.

### Skip

**Skip** on the card hides the offered version until a newer one is released. Nothing changes on the board.

## Updating automatically

The app never installs anything by itself. If you want updates without pressing Install, let a Home Assistant automation do it. This one
looks for new firmware every night at 04:00 and installs it if there is any:

```yaml
alias: Zigbee gateway, nightly firmware update
description: Looks for new gateway firmware at 04:00 and installs it.
mode: single
triggers:
  - trigger: time
    at: "04:00:00"
actions:
  - action: button.press
    target:
      entity_id: button.zigbee_gateway_check_for_new_firmware
  # The answer from GitHub arrives a few seconds later. Without an update this ends here after two minutes.
  - wait_template: "{{ is_state('update.zigbee_gateway_firmware', 'on') }}"
    timeout: "00:02:00"
    continue_on_timeout: false
  # Not while anything else is being updated: a Zigbee device in the middle of its own update would be interrupted.
  - condition: template
    value_template: >-
      {{ states.update | selectattr('attributes.in_progress', 'defined')
         | rejectattr('attributes.in_progress', 'eq', false) | list | count == 0 }}
  - action: update.install
    target:
      entity_id: update.zigbee_gateway_firmware
```

To add it, open Settings, Automations & scenes, create a new automation, choose **Edit in YAML** from the menu and paste the text. The entity
names are those of a first installation; if you renamed the entities, use your names.

Before you rely on it:

- **Zigbee pauses** for about a minute on a night with an update, and nobody is watching. If the new firmware fails its check, the app
  puts the old one back, which takes longer. Automations that need Zigbee at that time will not work then.
- **You do not read the release page first.** Whatever the release list offers is installed on your board. With **Offer test versions**
  switched on, that includes pre-releases.
- **A version you skipped is not installed.** Press Skip on the card to keep a version off the board.
- **A failed update is tried again every night,** with its pause, until you press Skip or a newer version appears. Look at
  **Update status** from time to time, or add a notification to the automation.
- The automation has been checked for its syntax and its conditions on a Home Assistant with the app. A night on which it really installed
  a new version has not happened yet.

## The buttons

| Button | What it does | Zigbee | When to use it |
|---|---|---|---|
| Check for new firmware | Asks GitHub now | keeps running | You do not want to wait for the next check |
| Read version from board | Asks the board which firmware it runs, and so which kind of board it is. Also accepts a replaced board | short pause | The version is "not read yet" or in doubt, or you have changed the board |
| Test connection to the board (disabled at first) | Puts the board into update mode and reads from it. Changes nothing | short pause | Before the first update, or after "could not be switched to update mode" |
| Rehearse update (disabled at first) | Does everything an update does except change to the new firmware. Refused if the running firmware fails the check and there is another one on the board | pause as for an update | To see whether updates will work on your machine |
| Return to previous firmware (disabled at first) | Goes back to the firmware that ran before the last update | short pause | The new firmware works but behaves worse |

To use a disabled button, an administrator opens it on the page of the device **Zigbee Gateway**, then its settings, and switches on **Enabled**.

### Going back to the previous firmware

1. Press **Return to previous firmware**.
2. The card then offers the newer version again. Press **Skip** so that you do not install it by mistake.

The previous firmware is kept on the board, so this needs no download. It is not available if there has been no update yet, if that
firmware did not pass the app's check, or after a rehearsal, because the rehearsal uses the same space. The status then says `There is no earlier firmware on the board to return to.`

## What the messages mean

A failure does not raise a red alert in Home Assistant. The reason is in the card's summary and in **Update status**. Version numbers and dates are examples.

### After an update

| Message | What to do |
|---|---|
| `Updated to 0.2.0 on 26 Dec, 14:05. Zigbee is running again.` | Nothing |
| `Firmware 0.2.0 is installed and the Zigbee app is running, but Home Assistant has not reconnected yet. If devices stay unavailable, open Settings, Devices & services, Zigbee Home Automation and choose Reload.` | Wait a minute or two. If devices are still unavailable, reload the integration as described |
| `0.2.0 did not start correctly, so 0.1.0 was restored. Please report this.` | Zigbee runs on the old firmware. Press Skip, and [report the problem](https://github.com/ConorShore/esphazigbeegw/issues) with the app's log |
| `The update was interrupted. The gateway is running 0.1.0. Press Install to try again.` | Press Install when a pause suits you |
| `The firmware is fine, but the Zigbee app did not start. Open Settings, Apps, Ziggurat Zigbee Server and press Start.` | Start the Ziggurat app. If it stops again, read its log. This app also tries again every 5 minutes |
| `The Zigbee app did not start. Open Settings, Apps, Ziggurat Zigbee Server and press Start.` | The same, alone or together with another message |
| `The firmware could not be checked, because another program is using the board. Press "Read version from board".` | Stop the other program, then press the button. The new firmware is then checked, and replaced by the old one if it is faulty. The app also tries this by itself a few times |
| `The firmware could not be checked, because the connection to the board broke. Press "Read version from board".` | Check the cable, then press the button. Everything else as for the message above |
| `The firmware could not be checked, because its answers came too slowly. Press "Read version from board" when this computer is less busy.` | The same, once the Home Assistant machine has less to do |
| `0.2.0 did not start correctly, and the earlier firmware could not be restored. Press Install to try again, or flash the board by cable.` | Press Install once more. If that does not help, install the firmware by cable |

### Nothing was installed

| Message | What to do |
|---|---|
| `Not installed: the downloaded file is damaged or incomplete. Nothing was changed. Press Install to try again.` | Press Install again. If it keeps happening, report it |
| `Not installed: GitHub could not be reached. Nothing was changed. Check the internet connection and try again.` | Check the internet connection of the Home Assistant machine |
| `Not installed: this file is not firmware for this gateway. Nothing was changed.` | If the board is an ESP32-DevKitC-V4 whose version had not been read yet, or you have changed the board for one of the other kind, look at the card again: it now offers what fits. Otherwise check the option **Release list**. If it has the default value, report the release |
| `Not installed: the Ziggurat app uses a different serial device than this app. Choose the same device in both apps.` | Compare `device` in both apps. In the Ziggurat app `network_address` must be empty |
| `Not installed: another program is using the board. Nothing was changed.` | Stop any other app that uses the board, for example Zigbee2MQTT or a serial console, and try again |
| `Not installed: the board could not be switched to update mode. The old firmware is running.` | Try again. If it fails again, unplug the board, plug it in and use **Test connection to the board** |
| `Not installed: writing the new firmware failed. The old firmware is running. Press Install to try again.` | Press Install again. If it keeps failing, try another USB cable or port |
| `Not installed: the connection to the board broke. Nothing was changed. Press Install to try again.` | Check the cable, then press Install. If it keeps happening, try another USB cable or port |
| `Not installed: the firmware could not be checked, because its answers came too slowly. Try again when this computer is less busy.` | The board runs its old firmware. Try again when the Home Assistant machine has less to do. If it keeps happening, use **Return to previous firmware** if you can, or report it |
| `Not installed: the Home Assistant Supervisor gave no usable answer about the Zigbee app. Nothing was changed. Press Install to try again.` | Check the option **Zigbee app** and that this app is installed. If both are right, wait a few minutes and press Install again |
| `Not installed: the Zigbee app could not be stopped. Nothing was changed. Press Install to try again.` | Press Install again. If it keeps happening, stop the Ziggurat app by hand, look at its log, and start it again |
| `Not installed: the gateway runs 0.3.0, and 0.2.0 is not newer. Nothing was changed.` | Nothing. The card offered 0.2.0 because it had not read the version yet. The app installs only newer versions |
| `Rehearsal failed: the firmware that runs did not pass the check, and the other one on the board, which would be overwritten, may be the only good one. Nothing was changed.` | Install the offered update instead: it keeps whichever firmware works |
| A message with `The firmware that ran before was faulty, so the gateway now runs 0.1.0.` | The update was not completed, but the app found the running firmware faulty and changed to the other one on the board. Press Install again |
| `Not installed: the old firmware answers, but did not pass the check afterwards.` | Appears after a rehearsal, then with `Rehearsal failed:` in front. The board runs its old firmware. If Zigbee does not work, unplug the board and plug it in again. Report it |

The other buttons use the same messages with another beginning: `Version not read:`, `Connection test failed:`, `Rehearsal failed:` and `Not changed:`
(for the return to the previous firmware).

### The offer

| Message | What to do |
|---|---|
| `<summary> Zigbee pauses for about a minute during the update.` | This is the normal offer, with the summary of the release in front |
| `Version 0.3.0 needs a newer "Zigbee Gateway Firmware" app. Update that app first.` | Update this app under Settings, Apps. There is no Install button until then |
| `Version 0.3.0 must be installed once by cable from a computer. See the release page.` | Follow the release page, or stay on your version and press Skip |
| `GitHub could not be reached since 23 Dec.` | The gateway is not affected. Check the internet connection |

### The board

| Message | What to do |
|---|---|
| `The board does not answer. Unplug it, plug it in again and press Install.` | Do that. If it still does not answer, install the firmware by cable |
| `The board is not connected. Plug it in, or check the option "Gateway board" of this app.` | Do that. The message goes away by itself within about 10 seconds |
| `A different board is plugged in. Press "Read version from board" to accept it.` | Press the button if you changed the board on purpose. Otherwise check the option **Gateway board** |
| `This board has a different flash layout. It must be flashed once by cable.` | Install the complete firmware by cable once |
| `The boot area of the board is damaged and could not be repaired. Leave the board plugged in: after a power loss it will not start until it is flashed by cable.` | **Do not unplug the board and do not restart or switch off the machine.** Zigbee may go on working until then. Prepare a computer and the cable, then install the complete firmware by cable |
| `Not installed: the board runs firmware that this app does not recognise. Nothing was changed. It must be flashed once by cable.` | The board works as before. To use this app, install a release by cable once |
| `Not installed: the firmware on the board says that it is for another kind of board than the one that is plugged in. Nothing was changed. Flash the right firmware by cable, or report this.` | Do that. The app does not know what it can rely on, so it writes nothing |
| `Not installed: this is not a board that this app can update. Nothing was changed.` | Check the option **Gateway board**. The app updates only an ESP32-S3 with 16 MB of flash or an ESP32 with 4 MB, without secure boot or flash encryption |
| `last read on 26 Dec`, next to the version | The board was unplugged since the version was read. Press **Read version from board** if you want to be sure |
| `Switch on Watchdog for this app, so that an interrupted update can recover.` | Switch on **Watchdog** on this app's Info tab |

### Installing by cable

A cable is needed for the first installation, for a changed flash layout, and if the board no longer answers. Every
[release](https://github.com/ConorShore/esphazigbeegw/releases) has a file `esphazigbeegw-factory-<version>.zip` with instructions for this. You can also build the
firmware yourself with the [developer guide](https://github.com/ConorShore/esphazigbeegw/blob/main/docs/DEVELOPMENT.md).

## The "manager" permission

Home Assistant shows that this app has the role "manager". Two programs cannot use the board at the same time, so the app must stop the
Ziggurat app before an update and start it afterwards. Home Assistant has no smaller permission for that.

The role allows much more: an app that has it can control other apps, and also backups, Home Assistant itself and the host. This app uses
it only to read the settings and state of the Zigbee app you chose, and to stop and start it. It also reads its own state and the login of
the MQTT broker, and does not change any settings.
You can check this in the [source](https://github.com/ConorShore/esphazigbeegw/tree/main/host/gateway_firmware). If you do not want to give an app this permission, do
not install it, and update the board by cable.

The app opens no network port. It contacts GitHub to look for firmware and to download it, without a login.

## If something goes wrong

- **Zigbee is down and this app is not running:** start this app first. It finishes or undoes the update and starts Ziggurat again. If that does not
  help, start the Ziggurat app by hand.
- **The device Zigbee Gateway does not appear under MQTT:** look into this app's log. `no MQTT broker yet` means that Home Assistant knows no broker.
  Install and start the Mosquitto broker app; see [Before you start](#before-you-start).
- **The board does not answer:** if **Update status** says that the boot area is damaged, leave the board plugged in and prepare to flash it by cable. In every other
  case unplug it, wait a few seconds and plug it in again.
- **New firmware is on the board, but it was not checked,** because the app or the machine stopped or the board could not be reached: the check follows when this app
  starts again, when the board is back, or when you press **Install** or any button for the board. That press then only does the check. Zigbee pauses for it.
  Until then the board stays on the new firmware, even if that is faulty.

The app's own data is part of Home Assistant backups. It includes a copy of the board's boot area and the hardware address of the board, so do not
publish it. The log shows only the last 4 digits of an address.

## Removing the app

Uninstall it like any other app. The board keeps its firmware and Zigbee goes on. The device **Zigbee Gateway** can then be deleted under MQTT.
