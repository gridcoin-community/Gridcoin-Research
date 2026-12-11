# Building Gridcoin for macOS

This guide describes how to build the Gridcoin macOS client (Qt6) from source. These instructions match the official build process used in our CI/CD pipelines.

## Automatic Build Script

We have created a fairly comprehensive and easy to use build script that automates the macOS build (among other targets), ***build_targets.sh***, and its helper script, ***install_dependencies.sh***.

```
./build_targets.sh -h
Usage: ./build_targets.sh [OPTIONS]

Options:
  TARGET=<target>     Select build target. Options: native, depends, win64, all.
                      Default: all
  BUILD_TYPE=<type>   Set the CMake build type. Options: Release, Debug, RelWithDebInfo.
                      Default: RelWithDebInfo
  CLEAN_BUILD=<bool>  Force a clean build even if executables exist. Options: true, false.
                      Default: false
  SKIP_DEPS=<bool>    Skip installing system dependencies (step 1). Options: true, false.
                      Default: false
  USE_CCACHE=<bool>   Enable ccache compiler launcher. Options: true, false.
                      Default: false
  USE_QT6=<bool>      Use Qt6 for Linux Native build. Options: true, false.
                      Default: true (Set to false for Qt5)
  PARALLEL=<int>      Specify number of build threads to use (i.e. -j X).
                      Default: number of cpu threads reported by OS
  CC=<path>           Override C compiler for Native Linux build.
                      (e.g., CC=/usr/bin/gcc-13).
  CXX=<path>          Override C++ compiler for Native Linux build.
                      (e.g., CXX=/usr/bin/g++-13).
  --help, -h          Show this help message.
```

**The released app requires macOS 15 (Sequoia) or newer on Apple Silicon, and
macOS 14 (Sonoma) or newer on Intel.**

Those are the floors the dependency stacks impose rather than a preference.
Homebrew sets no deployment target when it builds a bottle, so a bottle's
minimum is simply whatever macOS it was compiled on, and the bundle's real floor
is the highest minimum among every library it ships -- not whatever
`LSMinimumSystemVersion` claims. Two things raise that floor without saying so:
a formula that publishes a bottle for a newer macOS (Homebrew prefers the
newest), and a formula with no bottle for your architecture at all, which is
built from source against the machine you are on. Qt 6.10 and later do not
support anything below macOS 13 in any case.

The ARM job runs on a macOS 15 runner, so its bottles carry a 15.0 minimum and
the Apple Silicon app declares 15.0. It used to run on macOS 14, but Homebrew has
moved Apple Silicon on macOS 14 to Tier 3 and no longer builds bottles for it
when a formula is revised. The Intel job keeps the 14.0 floor: it runs on
macOS 15, so every formula that Homebrew would raise above 14.0 by either route
is pinned to a keg built on a native Intel macOS 14 machine and mirrored to S3 --
see `contrib/devtools/macos-pinned-kegs.txt`, which records why each one is
there. Both jobs then verify the finished DMG: the packaging step measures the
`LC_BUILD_VERSION` minimum of every Mach-O in the bundle and fails if any of them
needs a newer macOS than the version the bundle declares.

The released binaries declare the floor explicitly: CI passes
`-DCMAKE_OSX_DEPLOYMENT_TARGET` (see `MACOS_DEPLOYMENT_TARGET` in
`.github/workflows/cmake_production.yml`), and the app bundle substitutes it into
`LSMinimumSystemVersion`. `CMakeLists.txt` carries the Intel value, 14.0, as the
project default for builds that do not pass one; pass
`-DCMAKE_OSX_DEPLOYMENT_TARGET=15.0` for an Apple Silicon bundle that matches the
release.

The default is never newer than the Mac doing the build. On a Mac older than
macOS 14 it is that Mac's own version instead (12.0 on Monterey), so the app
launches on the machine that built it; configure warns, because that is below
the floor any release supports. A `MACOSX_DEPLOYMENT_TARGET` set in the
environment replaces the default and is used as given, with no cap and no
warning; `-DCMAKE_OSX_DEPLOYMENT_TARGET` overrides both. The target is stored in
the build directory's CMake cache and kept when that directory is reconfigured,
so after upgrading macOS, configure a fresh build directory or pass `-D`.

If you use the build helper script above:

1. Ensure that you clone the repo and select the desired branch using step 3 below (if not already done)
2. Run the build_targets.sh helper script. Here is an example command:

```
./build_targets.sh TARGET=macos BUILD_TYPE=Release CLEAN_BUILD=true USE_CCACHE=true
```

3. Run the application using step 6 below and/or create the installation package via step 7.

## Step-by-step

### Prerequisites

1. macOS 14 (Sonoma) or newer is required to build. On Apple Silicon, macOS 14 is
   a Homebrew Tier 3 configuration, so expect some formulae to build from source
   there.
2. Xcode Command Line Tools: Install these by running the following in your terminal:

```
xcode-select --install
```

3. Homebrew: The standard package manager for macOS (see [https://brew.sh](https://brew.sh)). If you don't have it, install it by running the following in your terminal:

```
/bin/bash -c "$(curl -fsSL https://raw.githubusercontent.com/Homebrew/install/HEAD/install.sh)"
```

### 1. Install Dependencies

We use Homebrew to install the required libraries (Qt6, Boost, OpenSSL, etc.) and build tools.

Open your terminal and run:

```
brew update
brew install qtbase qttools qtsvg qttranslations qtdeclarative boost openssl libevent miniupnpc qrencode ccache cmake
```

Then pass the brew prefix when you configure (e.g.
`-DCMAKE_PREFIX_PATH=$(brew --prefix)`) so CMake sees the aggregate linked Qt
view. With the Qt formulae split like this, qtbase's own `Qt6Config` cannot
resolve the Svg and LinguistTools components, which live in the qtsvg and
qttools kegs.

Note the Qt SUBSET above rather than the `qt` meta-formula, which is what most
Qt build instructions tell you to install. `qt` depends on qtwebengine, which
Gridcoin does not use and which has no bottle on the configurations Homebrew has
wound down to Tier 3 -- every x86_64 Mac, and Apple Silicon on macOS 14. There,
`brew install qt` silently starts building qtwebengine from source: hours of
compilation that, on macOS 14, then fails outright. Requesting the subset avoids
pulling it in at all. On Apple Silicon running macOS 15 or newer, `brew install
qt` does still work if you prefer it.

On Intel macOS the Qt formulae and `openssl@3` have no bottle at any tag, so
those will source-build and take hours. CI does not pay that cost: it restores
prebuilt kegs at pinned versions from the project's S3 mirror, via
`contrib/devtools/macos-restore-pinned-kegs.sh` and
`contrib/devtools/macos-pinned-kegs.txt`. You can use the same script locally on
an Intel Mac, provided your Homebrew prefix is `/usr/local` -- the kegs carry
absolute paths. The script restores the kegs. Of the other formulae they
depend on, it installs only the ones you name after the manifest on its command
line, and it prints the rest, with the ones your machine does not have in a
list of their own. If the build fails for want of one, run the script again
with that formula named. Homebrew may build it from source.

### 2. Get the Source Code

Clone the repository and enter the directory (substitute the desired branch if not master):

```
git clone https://github.com/gridcoin-community/Gridcoin-Research.git
cd Gridcoin-Research
git checkout master
```

### 3. Configure the Build

We need to tell CMake where Homebrew installed Qt and OpenSSL. We do this dynamically using brew --prefix.
Create a build directory and configure the project by running the following in the terminal:

```
# Set paths for Homebrew libraries. QT6_PATH is the brew prefix itself, not
# `brew --prefix qt`: the Qt subset installed above leaves no `qt` keg to point
# at, and the prefix is what exposes the aggregate linked lib/cmake view.
QT6_PATH=$(brew --prefix)
OPENSSL_ROOT=$(brew --prefix openssl@3)

# Configure CMake
cmake -B build \
  -DCMAKE_PREFIX_PATH="$QT6_PATH" \
  -DENABLE_GUI=ON \
  -DENABLE_QRENCODE=ON \
  -DENABLE_UPNP=ON \
  -DENABLE_TESTS=ON \
  -DUSE_QT6=ON \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DOPENSSL_ROOT_DIR="$OPENSSL_ROOT" \
  -DCMAKE_C_COMPILER_LAUNCHER=ccache \
  -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
```

#### Build Types
 * RelWithDebInfo (Recommended): Optimized, but includes debug symbols.
 * Release: Fully optimized, smaller binaries.
 * Debug: Unoptimized, useful for development and debugging.

### 4. Compile

Start the compilation process. This will use all available CPU cores automatically. Note that Gridcoin compilationi requires about 1 GB per core when parallel compiling, so if you are limited on memory, you may want to substitute a lower number than is automatically determined by sysctl -n hw.logicalcpu.

```
cmake --build build_macos -j $(sysctl -n hw.logicalcpu)
```

### 5. Run Tests (Optional)

It is highly recommended to run the self-tests to ensure the binary is functioning correctly.

```
ctest --test-dir build_macos --output-on-failure
```

### 6. Run the Application

You can run the application directly from the build folder:

```
./build_macos/bin/gridcoinresearch.app/Contents/MacOS/gridcoinresearch
```

### 7. Create the DMG Installer (Optional)

If you want to create a distributable disk image (.dmg), you can use CPack (included with CMake).

```
cpack -G DragNDrop --config build/CPackConfig.cmake -B release_packages
```

The resulting .dmg file will be located in the release_packages directory.
