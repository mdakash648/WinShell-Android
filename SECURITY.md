# Security

## What to expect

Programs run with the rights of the Android app that hosts them, and nothing more: Android's own sandbox is the boundary.
Inside it, PocketNT does not enforce Windows' boundaries. File permissions, restricted tokens and app containers are kept but
not checked, and a browser's sandbox protects less than on Windows. If you give the app access to all files, every
Windows program has it. Do not use PocketNT to open what you do not trust.

## Reporting

Please report privately, with *Report a vulnerability* on the repository's
[Security page](https://github.com/everettjf/PocketNT/security), not in a public issue. Of interest are above all:

- ways for a Windows program to get more than the app has;
- ways for another Android app to run programs in PocketNT or to read its files without the user;
- ways around the check of the downloaded Windows image.

That PocketNT does not enforce a boundary listed above is known. Only the latest version gets fixes.
