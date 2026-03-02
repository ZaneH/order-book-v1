# Order Book V1

See [00\_COURSEWORK.md](./docs/00_COURSEWORK.md) for the project specs. Inspired by
[alissawu/miniex](https://github.com/alissawu/miniex).

This project uses the [Google C++ Style Guide](https://google.github.io/styleguide/cppguide.html) and targets C++20.

## Build, Test, and Run

```bash
$ conan install . -s build_type=Debug
$ cmake --preset conan-debug
$ cmake --build --preset conan-debug
$ ctest --test-dir ./build/Debug --verbose
```

## Run Benchmarks

Initial performance considerations and optimizations are documented in [02_PERFORMANCE.md](./docs/02_PERFORMANCE.md).

```bash
$ conan install . -s build_type=Release
$ cmake --preset conan-release
$ cmake --build --preset conan-release
$ ./build/Release/orderbook_benchmark
```
