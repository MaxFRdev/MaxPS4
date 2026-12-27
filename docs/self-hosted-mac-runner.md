# Running the macOS CI jobs on your own Mac

GitHub's hosted macOS runners are shared and often busy. A busy queue left
MaxPS4's macOS jobs, the IPA build among them, waiting for an hour or more.
A Mac you own can take those jobs instead: the queue disappears and the IPA
comes out as fast as the Mac builds it.

The switch is the repository variable `MACOS_RUNNER`. When it is empty or
unset, every job stays on GitHub's runners. When it holds a runner label
(for example `self-hosted`), every fixed-macOS job runs on the runner with that
label. **Pull requests from forks always stay on GitHub's runners**, because
code from strangers must never run on your Mac.

## 1. Prepare the Mac (Apple Silicon recommended)

- **Xcode 26** from the App Store, opened once to accept its license.
  Then run `xcode-select -p`; it must print Xcode's `Contents/Developer`.
- **Homebrew**, then:
  `brew install ninja xcodegen cmake fmt boost nlohmann-json spdlog libusb rustup`
  and `rustup-init -y` (the pairing-file JIT library is built with Rust).
- **Python 3** (comes with Xcode's command-line tools).
- Enough disk space: about 30 GB for the FEX build caches and the IPA.

## 2. Register the runner

1. On GitHub, open the repository, then **Settings → Actions → Runners → New
   self-hosted runner**, and choose **macOS** and **ARM64**.
2. In Terminal on the Mac, run the commands GitHub shows: `mkdir actions-runner`, download, then `./config.sh …`.
   Keep the default labels (`self-hosted`, `macOS`, `ARM64`).
3. Install it as a service, so that it starts with the Mac:
   `./svc.sh install && ./svc.sh start`.

## 3. Keep strangers' code off the Mac

In **Settings → Actions → General → Fork pull request workflows from outside
collaborators**, choose **Require approval for all outside collaborators**.
The workflows already route fork pull requests to GitHub's runners; this
setting is a second lock.

## 4. Turn it on

Open **Settings → Secrets and variables → Actions → Variables → New repository
variable**. Set the name to `MACOS_RUNNER` and the value to `self-hosted`.

The next push runs its macOS jobs on the Mac. To go back to GitHub's runners,
delete the variable. Nothing else changes.

## Notes

- One runner runs one job at a time. If a push needs many macOS jobs, install
  a second runner on the same Mac (a second folder, `./config.sh --name mac-2`)
  to run two at once.
- Jobs that run on both Linux and macOS from a matrix send only their macOS
  entry to the Mac; the Linux and Windows entries stay on GitHub.
