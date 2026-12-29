# MOQ Plugin

## Introduction

This is an OpenMOQ plugin for OBS that streams video over [MOQ](https://datatracker.ietf.org/wg/moq/about/), using [openmoq/moq5](https://github.com/openmoq/moq5) as the underlying protocol implementation.

It supports H.264, HEVC and AV1 video, and AAC and Opus audio. MOQ is still an IETF draft, so the relay and the player need to support one of the MoQ drafts of the plugin: 16, 18 or 22.

## Installation

Download the package for your platform from the [releases page](https://github.com/openmoq/openmoq-plugin/releases/latest) and restart OBS after installing it:

* **Windows x64:** extract the `.zip` into `C:\ProgramData\obs-studio\plugins\`.
* **macOS 12 or later:** run the `.pkg` installer.
* **Ubuntu 24.04 x86_64:** `sudo apt install ./<package>.deb`.

See [Required OBS version](#required-obs-version) for the OBS build you need.

## Dependencies

* [libmoq](https://github.com/openmoq/moq5) (openmoq/moq5), MOQ protocol implementation, built with the `service` component. See [Required libmoq revision](#required-libmoq-revision) below.
* OBS Studio with support for services registered by plugins (see [Required OBS version](#required-obs-version) below).
* CMake 3.28+
* A C++ compiler with C++17 support (GCC 13+, Clang, or MSVC)

### Required OBS version

Selecting the MOQ service needs [obs-studio PR #12911](https://github.com/obsproject/obs-studio/pull/12911), which is merged into `master` and planned for OBS 33.2. Until then, build OBS Studio from `master`.

The [service options](#service-options) also need [openmoq/obs-studio PR #1](https://github.com/openmoq/obs-studio/pull/1). Without it, the plugin uses the defaults.

### Required libmoq revision

The revision CI builds against is pinned in [`.github/scripts/.libmoq-version`](.github/scripts/.libmoq-version): an openmoq/moq5 `main` revision with draft-22 support.

### Building libmoq (openmoq/moq5)

This plugin links against libmoq (openmoq/moq5) (`find_package(libmoq5 REQUIRED COMPONENTS service)`). libmoq must be built and installed on the system **before** configuring this plugin.

```bash
git clone https://github.com/openmoq/moq5.git
cd moq5
```

Then follow the build steps below from that checkout.

#### 1. Build and install libmoq

libmoq's picoquic-backed adapters (`MOQ_BUILD_PQ_THREADED`, used by the service tier here) need picoquic's private `picoquic_internal.h`, which picoquic does not install. Because of that, libmoq must be built in "source-tree mode": pointed at a picoquic source checkout plus a built picotls, rather than at any picoquic already installed on the system.

```bash
# Fetch pinned picoquic + picotls sources and build picotls.
# Prints (and writes to .deps/picoquic-ci/picoquic_deps.env) the two paths
# needed below.
scripts/setup_picoquic_deps.sh

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DMOQ_BUILD_SERVICE=ON \
  -DMOQ_BUILD_MSF=ON \
  -DMOQ_BUILD_MEDIA_OBJECT=ON \
  -DMOQ_BUILD_ADAPTER_PICOQUIC=ON \
  -DMOQ_BUILD_PQ_THREADED=ON \
  -DMOQ_BUILD_ADAPTER_PICO_WT=ON \
  -DMOQ_BUILD_PICO_WT_MANAGED=ON \
  -DMOQ_BUILD_TESTS=OFF \
  -DCMAKE_INSTALL_PREFIX=/usr/local \
  -DMOQ_PICOQUIC_SOURCE_DIR="$(pwd)/.deps/picoquic-ci/picoquic" \
  -DMOQ_PICOTLS_PREFIX="$(pwd)/.deps/picoquic-ci/picotls/build"

cmake --build build -j"$(nproc)"
cmake --install build
```

#### 2. Configure this plugin against libmoq

Because libmoq was built in source-tree mode, anything that consumes it via `find_package(libmoq5)`, including this plugin, re-triggers the same picoquic resolution (`libmoq5Config.cmake` calls `find_dependency(Picoquic)`). So this plugin's own configure needs the same two picoquic variables, **and** needs OBS's default warnings-as-errors disabled.

```bash
cmake -S . -B build \
  -DMOQ_PICOQUIC_SOURCE_DIR=</path/to/moq5/>.deps/picoquic-ci/picoquic \
  -DMOQ_PICOTLS_PREFIX=</path/to/moq5/>.deps/picoquic-ci/picotls/build \
  -DCMAKE_COMPILE_WARNING_AS_ERROR=OFF

cmake --build build -j"$(nproc)"
```

#### Building in CI

CI does the same thing automatically: [`.github/scripts/build-libmoq`](.github/scripts/build-libmoq) builds and installs libmoq into `.moq-deps/libmoq/prefix` at the revision pinned in `.github/scripts/.libmoq-version`, then exports `MOQ_PICOQUIC_SOURCE_DIR`, `MOQ_PICOTLS_PREFIX` and `CMAKE_PREFIX_PATH` for the plugin build that follows. To move to a different libmoq, change `MOQ5_REF` there to a commit SHA, a branch name or a ref such as `refs/pull/<n>/merge`; the build cache is keyed on the SHA it resolves to, so tracking a branch or a PR still picks up new commits.

On macOS the plugin is a universal binary, so libmoq and picotls are built for both `arm64` and `x86_64` in a single pass. OpenSSL cannot be built that way, its build system handles one architecture per tree, and neither obs-deps (mbedtls only) nor Homebrew (single-arch) ships a universal one, so [`.github/scripts/build-openssl-macos`](.github/scripts/build-openssl-macos) builds each slice separately and `lipo`s the static archives together. It runs before `build-libmoq` and exports `OPENSSL_ROOT_DIR`. OpenSSL is linked statically, so the plugin carries no Homebrew runtime dependency.

#### Installing the built plugin

Copy the resulting shared object into your OBS install's plugin directory, e.g.:

```bash
cp build/obs-moq.so </path/to/obs-install>/lib/x86_64-linux-gnu/obs-plugins/
```

## Usage

1. Select the MOQ service in OBS's stream settings.
2. In the **Server** field, enter the URL of the MOQ relay you want to publish to: `moqt://host:port` for raw QUIC, or `https://host:port/path` for WebTransport.
3. In the **Stream Key** field, enter the MOQ namespace in MoQT's serialized name form (draft-ietf-moq-transport-18 §1.5): the namespace fields joined by a dash (`-`). The characters `a-z`, `A-Z`, `0-9` and `_` are written as themselves, and any other byte as `.` plus two lowercase hex digits.

| Stream Key | Namespace sent |
|---|---|
| `live-user123` | `["live", "user123"]` |
| `example.2enet-live` | `["example.net", "live"]` |
| `moq.2dtest-a` | `["moq-test", "a"]` |
| `live/user123` | rejected: write `/` as `.2f` |
| `live--user123` | rejected: fields cannot be empty |

A stream key that is not in this form stops the output before it connects, and the OBS log says how to spell it.

### Service options

* **Skip TLS certificate verification**: off by default. Only use it for testing, e.g. with a self-signed certificate.
* **MoQ draft version**: **Automatic** (the default) negotiates the highest draft supported by both the plugin and the relay. Picking a draft forces it.
* **MSF catalog version**: **Latest** (the default) publishes the newest MSF revision supported by the libmoq this plugin was built with.
* **Additional canvases**: see below.

### Multitrack: publishing additional canvases

The MOQ service settings end with **Additional canvases**, a checkbox for every
canvas OBS has registered.

With none checked (the default), nothing changes: one `video` track, one `audio`
track, on the stream key as the namespace. Each checked canvas is encoded in
parallel with the main one and published as **another video track in the same
broadcast**. Canvases come from plugins such as
[Aitum Vertical](https://github.com/Aitum/obs-vertical-canvas) (one portrait
canvas) or [Aitum Stream Suite](https://github.com/Aitum/obs-aitum-stream-suite)
(any number of canvases). Additional tracks are numbered in the order OBS lists
the canvases:

| Source canvas | Track | altGroup |
| --- | --- | --- |
| Main (landscape) | `video_main_1280x720` | 1 |
| Additional 1 (portrait) | `video_extra1_1080x1920` | 2 |
| Additional 2 (square) | `video_extra2_1080x1080` | 3 |
| — | `audio` (shared) | — |

Each additional canvas uses a copy of the main video encoder, with the same
settings and bitrate. OBS allows up to 10 video encoders per output, so at most
9 additional canvases can be checked.

### Common services

A provider can list its own MOQ service in OBS, next to the generic MOQ one, by
declaring it in [`data/services.json`](data/services.json):

```json
{
	"services": [
		{
			"id": "example",
			"name": "Example - MOQ",
			"servers": [
				{
					"name": "Primary ingest server",
					"url": "moqt://a.relay.example.com:443/moq"
				},
				{
					"name": "Backup ingest server",
					"url": "moqt://b.relay.example.com:443/moq"
				}
			],
			"fixed_settings": {
				"draft_version": 0,
				"skip_tls_verify": false
			}
		}
	]
}
```

Each entry becomes a service named `name`, with the id `moq_<id>`.

* `servers` are the relays the user picks from in the **Server** dropdown of the Stream page.
* `fixed_settings` is optional. Each MOQ service setting listed in it, such
  as `draft_version`, `msf_revision` or `skip_tls_verify`, is hidden from the
  service settings and always applied with the given value. The settings not
  listed stay visible and editable.

## Tested against

This plugin has been, and continues to be, tested using:

* [moqx](https://github.com/openmoq/moqx)
* [moq-playa](https://github.com/openmoq/moq-playa)

## Reporting issues

Report bugs and request features in [GitHub Issues](https://github.com/openmoq/openmoq-plugin/issues). For bugs, include the OBS version, the operating system, the relay you publish to and the OBS log (**Help -> Log Files**).

## License

GPL v2 or later, see [LICENSE](LICENSE).
