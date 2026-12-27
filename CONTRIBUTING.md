# Contributing

Start with [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): it covers setup, tests, source layout and the rules of the radio loop.

## Proposing a change

1. For anything larger than a fix, open an issue first and say what problem it solves. Changes to a public header or to Spinel
   behaviour affect several components; see [docs/INTERFACES.md](docs/INTERFACES.md).
2. Keep a pull request to one subject.
3. Run the host tests ([DEVELOPMENT.md, section 9](docs/DEVELOPMENT.md#9-tests)) and add one for what you changed.
   [Continuous integration](docs/DEVELOPMENT.md#15-continuous-integration) repeats them and builds the firmware and the update app's image, but it has no board, so
   say in the pull request what you ran on hardware and what you did not.
4. The code compiles without a compiler warning, with every warning on: [DEVELOPMENT.md, section 17](docs/DEVELOPMENT.md#17-compiler-warnings)
   says what that means and how an exception is recorded.
5. Update the documents your change makes wrong.

Reports from other hosts are useful too, especially whether the
[CH343P corruption](docs/research/08-ch343-macos-corruption.md) occurs on Linux.

## Radio changes come with a measurement

A change to reception, transmission, ACK timing or anything else that runs on core 1 needs numbers from a real board: before and
after, with method, sample size and commit. Put them in `docs/measurements/`
([what a document must state](docs/DEVELOPMENT.md#12-measurements)). If you have no board, say so and mark the assumption `UNVERIFIED-HW:` in the
source. Label estimates as estimates.

The radio path is uncalibrated and has had no RF compliance testing. Do not raise the transmit power limit, and test only on a channel you may use.

## Do not commit

- **Captures of other people's radio traffic**, in any form: pcap files, logs with frame contents, network identifiers or hardware
  addresses. This applies to encrypted traffic as well. Use your own test network or synthetic frames.
- Network keys, Wi-Fi credentials, LAN addresses, or hardware addresses of your devices.
- The sources that `scripts/fetch-deps.sh` fetches, or build output.

## Licence

The project is licensed under **AGPL-3.0-or-later** ([LICENSE](LICENSE)). By submitting a contribution you agree that it is
licensed under the same terms and confirm that you have the right to submit it. If you adapt code from elsewhere, its licence must be compatible; name the source and
keep its copyright notice.
