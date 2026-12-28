# Known vulnerabilities in what the project uses

How a published vulnerability in somebody else's code that this project ships or builds with is found, and what happens then. Reporting a
vulnerability in the project itself is the subject of the security policy ([SECURITY.md](../SECURITY.md)).

## What is watched, and by whom

| What | GitHub's Dependabot alerts | The daily run, [`vulnerabilities.yml`](../.github/workflows/vulnerabilities.yml) |
|---|---|---|
| Python packages of the update app (`requirements.txt`) | yes | yes |
| Python tools of the pipeline (`scripts/ci/*/requirements.txt`) | yes | no: they are not shipped |
| Node packages of `host/z2m` (`package-lock.json`) | yes | no: a test tool, not shipped |
| GitHub actions | **no**: GitHub makes alerts only for actions named by a version, and ours are pinned by commit. The weekly version updates of `dependabot.yml` raise them | no |
| ESP-IDF, FreeRTOS, Mbed TLS, the compiler's libraries | **no** | yes, by CPE from the National Vulnerability Database |
| Alpine packages, Python and `tempio` in the app's base image | **no** | yes |
| The radio driver, TLSF, picolibc, Espressif's closed libraries, s6-overlay, bashio, jemalloc | **no** | named in the lists, but no database knows them or their versions: a report about them is found only by reading their projects' pages |
| The chip and its ROM | **no** | no |

Dependabot reads the package files in the repository. It has no idea of ESP-IDF, of a source fetched by a script, or of what is inside
a container image. *Alerts* tell about a vulnerable package; *security updates* also open the pull request that raises it. Both look at `main`
only, not at releases. Both are repository settings and on since 2026-12-27, as is private
vulnerability reporting, which lets somebody report a flaw in this project without a public issue. Alerts are under "Security" on GitHub.

The daily run builds the firmware and the app's image from `main`, makes their [bills of materials](DEVELOPMENT.md#bills-of-materials) and compares
them with the databases, and with them the lists of the latest firmware release, whose parts stay the same while new reports appear. For a
release made before there were lists it compares ESP-IDF and radio driver in the manifest with `main`, and fails if they differ.

## What needs action

| Finding in | Result |
|---|---|
| the firmware, of `main` or of the latest release; any severity | the run fails |
| a package that the update app pins; any severity | the run fails |
| the app's base image, in Python or a library that the app's program loads; high, critical or unrated | the run fails |
| anything else in the base image | listed in the summary. The program does not load it, or the severity is lower, and only Home Assistant can correct it |

The result is in the summary of the run. GitHub sends an e-mail about a failed scheduled run to whoever last changed the schedule in the
workflow file, if that account's notifications for Actions are on. No pull request fails because of a finding: only one that changes this check
starts it, and then findings are shown without failing. GitHub stops schedules in a public repository after 60 days without activity.

## What to do with a finding

1. Read the report. Is the affected function in our build, and can somebody reach it? The firmware has no Wi-Fi, Bluetooth or network
   connection of its own; what it reads from outside is radio frames and the serial port.
2. **It applies.** Raise the part and let the pipeline test it. For the firmware make a release, for a critical one at once; a new ESP-IDF also needs
   the measurements of [CONTRIBUTING.md](../CONTRIBUTING.md) on a board. For the update app raise its version, or Home Assistant does not build
   it again, and users keep the old image.
3. **It is in the base image.** Look for a newer base image and proceed as for the update app. If there is none, wait for it, or enter the
   finding as in 4 with a date a few weeks ahead.
4. **It does not apply.** Add it to [`reviewed.json`](../scripts/ci/sbom/reviewed.json) with the reason, by pull request. An entry holds for one version of
   one part and until its date; after that the finding is back.

Espressif's own statements about ESP-IDF's versions of FreeRTOS and Mbed TLS come with the list and count as reviewed.

## How the scanner was chosen

Compared on 2026-12-27 with the lists of that day and with one of deliberately old parts (ESP-IDF 5.0.1, Mbed TLS 3.6.0, `cryptography` 41.0.0,
Alpine's `openssl` 3.3.0-r0):

| Tool | ESP-IDF and its parts | Python | Alpine | Remarks |
|---|---|---|---|---|
| **grype** 0.124.0 | yes: 17 in ESP-IDF, 12 in Mbed TLS, 5 in FreeRTOS | yes | yes | one database file, no key |
| osv-scanner 2.8.1 | nothing | yes | yes | OSV has no entries under the names of these parts |
| trivy 0.77.0 | nothing | yes | nothing from this list | |
| `esp-idf-sbom check` 1.5.0 | yes | no | no | asks the NVD part by part. Without a key 77 seconds, and it stopped with "too many requests" when two ran at once. It knows Espressif's newest exclusions |

In every run the scanner first gets [`old-parts.cdx.json`](../scripts/ci/sbom/old-parts.cdx.json) and has to report each of its four parts. If it does not, or the
database cannot be fetched or is out of date, the run fails and says that the check does not work.

Dependabot cannot be tested in the same way: it makes alerts for `main` only, and an old package does not belong there. Its data were tested on
2026-12-27 with a branch, since deleted, that pinned `cryptography` 41.0.0 for the update app: GitHub's comparison of the branch with `main` named 11
advisories for it, and none for the version on `main`. An alert itself has not been seen.
