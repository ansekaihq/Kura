# Kura guide

Turkish: [README.tr.md](README.tr.md).

This is the reading guide of Kura: the object store of Ansekai: a C++23 library on Tsunagi that keeps objects in buckets on disk with a log, uploads in parts and a way to follow the store. Each module has a folder with an index page (`README.md`) and part files that explain every symbol in plain words, in English (`en/`) and in Turkish (`tr/`). The system-level view of each module is in its `ARCHITECTURE.md` file.

## Modules

### Modules

| Module | English | Türkçe | Architecture | What it is |
|---|---|---|---|---|
| `kura-core` | [en](en/kura-core/README.md) | [tr](tr/kura-core/README.md) | [EN](../src/ARCHITECTURE.md) / [TR](../src/ARCHITECTURE.tr.md) | The object store: log, segments, buckets, uploads, following. |
| `kura-tests` | [en](en/kura-tests/README.md) | [tr](tr/kura-tests/README.md) | [EN](../tests/ARCHITECTURE.md) / [TR](../tests/ARCHITECTURE.tr.md) | The tests, with a power cut file system. |

## Reading order

1. `kura-core`: start here.
2. `kura-tests`.
Then read the root README and `CONTRIBUTING.md` before the first change.

## Contributing

To change something, read [CONTRIBUTING.md](../CONTRIBUTING.md) first; it also says how to keep this guide up to date.
