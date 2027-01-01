# Security

landfall holds Accessibility permission, sees keyboard events and listens on a local socket. A mistake in any of these can matter.

## Report a problem

Use [private vulnerability reporting](https://github.com/akunbeben/landfall/security/advisories/new) on GitHub. Do not open a public issue.

Say which version you run, what an attacker needs first, and how to repeat it. One person maintains this project, so there is no promised response time. Fixes go into the next release. Older releases get none.

## The signature

Releases since 0.5.2 are signed with a key of this project, not with an Apple developer certificate. macOS ties the Accessibility permission to that key, so an update keeps it. The key is a secret of the release workflow. Its certificate has the SHA-1 fingerprint `7861e8861550fa7a9968d6888b383937604afc4b`. `codesign -d -r- ~/.local/bin/landfall` shows it.

## What counts

- Another user of the Mac, or anything on the network, can reach the socket or control landfall.
- Key presses are stored, logged or sent anywhere.
- Something that landfall only reads, such as a window title or an app name, makes it run a command or crash.
- A crafted request on the socket corrupts memory.
- The saved layout or a log holds window titles.
- `install.sh` installs a file that does not match its checksum, or writes outside the home folder.

## What does not count

- Programs that already run as your user can control landfall through its socket. That includes `dispatch exec`, which runs a command. The socket checks the user, not the program. Commands started this way can share the Accessibility permission of landfall.
- Your own config can run any command with `exec`. Read a config before you copy it.
