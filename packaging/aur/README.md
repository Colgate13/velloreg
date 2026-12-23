# AUR package

`PKGBUILD` and `.SRCINFO` for the [AUR](https://aur.archlinux.org/).
They build the tagged release with `make pkg-install PREFIX=/usr`.

For a new release: bump `pkgver` (and reset `pkgrel=1`), update
`sha256sums` with `updpkgsums`, regenerate `.SRCINFO` with
`makepkg --printsrcinfo > .SRCINFO`, and push both files to the AUR repo.
