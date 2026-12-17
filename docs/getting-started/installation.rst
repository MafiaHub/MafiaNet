Installation
============

Requirements
------------

* CMake 3.21 or higher
* C++17 compatible compiler
* libsodium 1.0.18 or higher (``libsodium-dev`` on Debian/Ubuntu, ``brew install libsodium`` on macOS, ``vcpkg install libsodium`` on Windows)
* pkg-config on Linux and macOS: recommended, not required. ``Findsodium.cmake`` asks it where
  libsodium is installed; without it, libsodium is looked up in the default library and include paths
  (set ``CMAKE_PREFIX_PATH`` for any other location).

Platform-specific requirements:

* **Windows**: Visual Studio 2019 or later, ws2_32 library
* **Linux/macOS**: pthread library

Getting the Source
------------------

Clone the repository:

.. code-block:: bash

   git clone https://github.com/MafiaHub/MafiaNet.git
   cd MafiaNet

Building
--------

See :doc:`building` for detailed build instructions.

Using an installed MafiaNet
---------------------------

``cmake --install`` installs both libraries and a CMake package, so a project only needs
``find_package(MafiaNet REQUIRED)`` with the install prefix in ``CMAKE_PREFIX_PATH``. The package works in a
project that enables only C++ (``project(Game LANGUAGES CXX)``).

.. code-block:: cmake

   find_package(MafiaNet REQUIRED)
   target_link_libraries(game PRIVATE MafiaNet::MafiaNet)        # shared library
   # or: target_link_libraries(game PRIVATE MafiaNet::MafiaNetStatic)

* ``MafiaNet::MafiaNet`` (shared) needs no libsodium development files: the library itself references
  (or, when it was built against a static libsodium, contains) libsodium.
* ``MafiaNet::MafiaNetStatic`` needs them: your program links libsodium too, of the same kind (static or
  shared) MafiaNet was built against, which the package records. If libsodium cannot be found, the package
  still loads, and only a target that links ``MafiaNet::MafiaNetStatic`` fails to configure.

``ci/consumer`` in the repository is a minimal project of this kind; CI builds it against an installed
package on Linux, macOS and Windows.

Release archives
----------------

Every GitHub release attaches prebuilt install trees (``MafiaNet-<version>-<platform>``). How they link libsodium:

.. list-table::
   :header-rows: 1

   * - Archive
     - ``MafiaNet`` (shared)
     - ``MafiaNetStatic``
   * - ``linux-x86_64`` (built on Ubuntu 22.04)
     - Links the system's shared ``libsodium.so.23`` (``libsodium23`` package) at run time.
     - Link the shared libsodium too (``libsodium-dev``).
   * - ``linux-x86_64-tsan``
     - Not included.
     - Built with ``-fsanitize=thread``; link the shared libsodium (``libsodium-dev``). See below.
   * - ``macos-x86_64``, ``macos-arm64``
     - Links Homebrew's shared libsodium (``brew install libsodium``) at run time.
     - Link the shared libsodium too.
   * - ``windows-x64``, ``windows-x86``
     - Contains libsodium (static, ``/MD``): nothing to install.
     - Link the static libsodium (vcpkg ``x64-windows-static-md`` / ``x86-windows-static-md``), found through
       ``sodium_DIR`` / ``CMAKE_PREFIX_PATH`` or vcpkg's ``unofficial-sodium`` package.

The ``linux-x86_64-tsan`` archive holds only the static libraries (MafiaNet and its bundled Flecs, Opus and RNNoise),
compiled with ThreadSanitizer, for a consumer's own ThreadSanitizer build: TSan needs every library in the process
instrumented. Link it only into a ``-fsanitize=thread`` build, and run that with ``ci/tsan.supp`` (shipped in the
archive as ``share/MafiaNet/tsan.supp``) among the suppressions.
