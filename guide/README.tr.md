# Kura rehberi

İngilizce: [README.md](README.md).

Bu, Kura için okuma rehberidir: Ansekai'nin nesne deposu: Tsunagi üzerinde, nesneleri diskte kovalarda günlük, parçalı yükleme ve depoyu takip yoluyla tutan C++23 kitaplığı. Her modülün bir klasörü, bir dizin sayfası (`README.md`) ve her sembolü sade sözlerle anlatan parça dosyaları vardır; İngilizce (`en/`) ve Türkçe (`tr/`). Her modülün sistem düzeyindeki görünümü kendi `ARCHITECTURE.tr.md` dosyasındadır.

## Modüller

### Modules

| Modül | İngilizce | Türkçe | Mimari | Ne olduğu |
|---|---|---|---|---|
| `kura-core` | [en](en/kura-core/README.md) | [tr](tr/kura-core/README.md) | [EN](../src/ARCHITECTURE.md) / [TR](../src/ARCHITECTURE.tr.md) | Nesne deposu: günlük, parçalar, kovalar, yüklemeler, takip. |
| `kura-tests` | [en](en/kura-tests/README.md) | [tr](tr/kura-tests/README.md) | [EN](../tests/ARCHITECTURE.md) / [TR](../tests/ARCHITECTURE.tr.md) | Testler, elektrik kesintisi yapan dosya sistemiyle. |

## Okuma sırası

1. `kura-core`: buradan başla.
2. `kura-tests`.
Sonra ilk değişiklikten önce kök README ve `CONTRIBUTING.tr.md` oku.

## Katkı

Bir şeyi değiştirmeden önce [CONTRIBUTING.tr.md](../CONTRIBUTING.tr.md) oku; bu rehberin nasıl güncel tutulacağını da anlatır.
