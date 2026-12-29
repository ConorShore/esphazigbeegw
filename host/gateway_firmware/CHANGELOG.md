# Changelog

These are versions of the app. The firmware has its own versions and
[releases](https://github.com/ConorShore/esphazigbeegw/releases).

## 0.1.4

- Can put the firmware on a new board, without another computer. Choose the board under **New board** in
  the configuration; the device page then has the button **Install on a new board**. A board that is not empty is erased
  only after a second button that names it was pressed, and one that answers as a gateway never. So far this has
  worked on one real, erased board from a Mac, with the command line tool. From Home Assistant it has not been tried on a real one.
- Asks Home Assistant for the list of installed apps, to find out whether the Zigbee app is there. Only for that job.

## 0.1.3

- Takes over corrected versions of OpenSSL and six other Alpine packages that the base image does not have yet.

## 0.1.2

- An absurdly large waiting time in an answer from GitHub no longer makes the app ask again without a pause.
- A broker or a baud rate from the Supervisor that makes no sense no longer causes an internal error, or ends the app
  at its start.

## 0.1.1

- Gives up its exclusive use of the serial port when it closes it. On Linux the port could otherwise stay closed to
  every program for as long as another program that had opened it earlier kept it open.

## 0.1.0

First version.

- Updates the gateway's firmware from the firmware card in Home Assistant while the board stays plugged in.
- Checks the new firmware after the update and goes back to the old one if it does not work.
- Checks the running firmware before an update, too. If only the other firmware on the board works, that one is kept.
- No firmware, new or old, counts as faulty before it has failed twice, the second time after a restart of the board. A
  broken connection or a computer that is too slow does not count as a failure. The one exception is a new firmware that
  reports a crash: the app goes back to the old one at once, if that one had passed.
- Does not install an older version from the card, also if the version on the board had not been read before.
- Says so if the board is not connected.
- Buttons to look for firmware, read the version, test the connection, rehearse an update and return to the previous
  firmware.
