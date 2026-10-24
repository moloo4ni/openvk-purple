# Protocol icons

The three PNG files are the official OpenVK logo rendered at the exact sizes
Pidgin 2 expects:

| File | Size |
| --- | --- |
| `openvk-16.png` | 16x16 |
| `openvk-22.png` | 22x22 |
| `openvk-48.png` | 48x48 |

Each file must be installed as `openvk.png` in the matching
`pixmaps/pidgin/protocols/<size>` directory. Pidgin loads the file as-is; if a
48x48 image is placed in the `16` directory, the protocol icon is displayed at
48x48.

The source image is the OpenVK GitHub avatar:

<https://avatars.githubusercontent.com/u/34790633?s=200&v=4>

Pidgin 2 loads protocol icons as PNG files from its data directory. It does not
use the SVG files under `protocols/scalable` for the account list, so only PNGs
are shipped.

The OpenVK name and logo belong to the OpenVK project. They are used here only
to identify the OpenVK protocol.
