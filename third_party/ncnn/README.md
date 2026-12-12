# ncnn 20261020, Windows x64 MinGW static build

The install tree of [ncnn](https://github.com/Tencent/ncnn) (BSD-3-Clause,
`LICENSE.txt`) used by the handwritten-math recognizer on Windows. ncnn
publishes no MinGW build, so this one is built from the release's source
archive with the Qt kit's compiler. Linux uses the official
`ncnn-20261020-ubuntu-2404.zip` release archive instead (see
`.github/dependency-digests.txt`).

`licenses/glslang/LICENSE.txt` is glslang's license, taken from the same source
archive (`glslang/LICENSE.txt`). This build has no Vulkan support and contains no
glslang code, but the official Linux archive is built with Vulkan and links
glslang into the application.

## Rebuilding

Source: `ncnn-20261020-full-source.zip` from the 20261020 GitHub release,
SHA-256 `699d9acc67489eee0993a551ca1ebc247bbf0f4e33babe1dec810e6a9a52b988`.
The archive has no top-level directory.

```bash
kit=C:/Qt/Tools/mingw1310_64/bin
unzip ncnn-20261020-full-source.zip -d ncnn-src
PATH="$kit:$PATH" cmake -S ncnn-src -B ncnn-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=$kit/gcc.exe -DCMAKE_CXX_COMPILER=$kit/g++.exe \
  "-DCMAKE_C_FLAGS=-Wa,-muse-unaligned-vector-move" \
  "-DCMAKE_CXX_FLAGS=-Wa,-muse-unaligned-vector-move" \
  -DNCNN_VERSION=20261020 -DNCNN_VULKAN=OFF -DNCNN_SHARED_LIB=OFF -DNCNN_OPENMP=ON \
  -DNCNN_SIMPLEOCV=OFF -DNCNN_BUILD_TOOLS=OFF -DNCNN_BUILD_EXAMPLES=OFF \
  -DNCNN_BUILD_BENCHMARK=OFF -DNCNN_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX=ncnn-install
PATH="$kit:$PATH" cmake --build ncnn-build
cmake --install ncnn-build
```

Then copy `ncnn-install/include` and `ncnn-install/lib` here and remove
`lib/pkgconfig`.

- `-Wa,-muse-unaligned-vector-move`: GCC on Windows does not keep the stack
  32-byte aligned for AVX spills, and ncnn's AVX/AVX-512 kernels crash on aligned
  moves without it.
- `-DNCNN_VERSION=20261020`: without it ncnn stamps the build date, and
  `cmake/Ncnn.cmake` requires 20261020.
- OpenMP stays on. ncnn's own `NCNN_SIMPLEOMP` runtime does not compile with
  MinGW; `cmake/Ncnn.cmake` links GCC's `libgomp.a` statically instead of
  `libgomp-1.dll`.
