# CI build of RPCS3 PORT FOR PS4 0.40

Unofficial build. Not affiliated with Sony Interactive Entertainment, the RPCS3 team, or the port's authors.

## Credits

- **RPCS3**: the RPCS3 team and contributors, https://github.com/RPCS3/rpcs3, GPL-2.0.
- **PS4 port**: Roberix Studio & Mifi Studios, https://github.com/RoberixStudios/rpcs3-port-for-ps4
  (credits as in the `README.md` of commit `2adfc9759179f6104d0333f8b7fe38d17b4e3d6c`; the upstream `main`
  branch carries a later credits edit, which is left as upstream wrote it).
- **orbis-compat, orbis-porting-kit**: orbis-ports (Mikołaj Mikołajczyk), MIT.
- **OpenOrbis PS4 Toolchain**: OpenOrbis contributors.
- **Original CI workflow**: Eduardo7881 / Eduardo1121,
  https://github.com/Eduardo7881/RPCS3-PORT-FOR-PS4 commits `7d5fdf30`..`38842150`, GPL-2.0.
  `workflows/build-ps4.yml` here is a modified version (2026-11).

## License

GPL-2.0, see `/LICENSE`; third-party components are listed in `/THIRD_PARTY_NOTICES.md`.
Do not remove or edit license texts or attributions. Whoever passes on a built PKG must also offer the
matching source: the exact commit named in `provenance.json`, including this folder and the pinned
dependencies in `deps.lock.json`.

## Files

| File | Purpose |
| --- | --- |
| `deps.lock.json` | Source pin and the URL, size, SHA-256 or commit of every dependency |
| `ci_tool.py` | Source verification, verified downloads, provenance manifest |

The built trees `rpcs3-ps4/` and `orbis-compat/` must stay identical to v0.40 for the `reference` variant.
