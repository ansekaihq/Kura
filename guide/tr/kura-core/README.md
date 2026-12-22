# kura-core — modül dizini

## Bu modül nedir

Ansekai bir oyun backend platformudur. Tsunagi, onun altındaki ağ ve dosya motorudur; io_uring üzerine kuruludur (io_uring, Linux'ta çekirdekten bloklamadan I/O istemenin bir yoludur). `Loop`, tek bir thread üzerinde çalışan ve callback'leri çalıştıran tek bir Tsunagi olay döngüsüdür.

Kura, Ansekai'nin nesne deposudur. "Nesne" denen dosyaları tek bir diskte tutar. Nesneler "bucket"larda durur; bucket, üst düzey bir klasör gibidir (S3'teki fikrin aynısı). `kura-core` modülü kütüphanenin kendisidir: adı `kura` olan bir C++23 statik kütüphane. İçinde genel API (`include/kura/store.hpp`), her şeyi diskte güvende tutan motor (`src/engine.cpp`), akış yazıcısı ve okuyucusu (`src/io.cpp`), bir depo klasörünü başlangıçtan ya da çökmeden sonra yeniden açan kod (`src/open.cpp`) ve iki küçük yardımcı (sağlama toplamları ve bayt kodlama) var.

Kura hiçbir zaman bir loop'u bloklamaz. Her disk çağrısı bir callback alır. Bir yazma ancak diske ulaştığında cevaplanır. Çökmeden ya da elektrik kesilmesinden sonra depo, bittiği son yazmada yeniden açılır ve geri verdiği her bayt bir sağlama toplamıyla kontrol edilmiştir.

Karşılaşacağın kelimeler:

- **nesne (object)**: bir anahtar, bazı baytlar, bir içerik türü ve birkaç metadata çifti.
- **chunk**: diskteki bayt birimi. 12 baytlık bir başlığı (magic, uzunluk, CRC) ve ardından verisi vardır. Bir chunk en fazla `Options::chunk_size` (varsayılan 1 MiB) kadardır.
- **segment**: chunk'ların art arda yazıldığı büyük, yalnızca sona eklenen dosya (`data/00000001.seg`).
- **log**: kayıt dosyası (`log/0000000000000001.log`). Her değişiklik (bucket oluştur, put, sil...) bir kayıttır. Çökmeden sonra loglar baştan oynatılıp bellek yeniden kurulur.
- **snapshot**: belleğin tamamını tutan tek dosya (`snapshot`). Log büyüyünce snapshot eski logların yerini alır.
- **sequence**: her değişiklikte bir artan sayaç. Replikalar (depoyu kopyalayan diğer node'lar) geçmişi izlemek için `changes(after)` çağırır.
- **compaction**: çoğu çöp olan segment'lerdeki canlı chunk'ları kopyalayıp boşalan segment'leri silmek.
- **multipart upload**: numaralı parçalar halinde gönderilip sonunda bayt kopyalamadan birleştirilen nesne.
- **group commit**: birçok yazmanın tek bir fsync'i paylaşması.
- **sync loop**: motorun fsync turlarını çalıştırmak için kullandığı, kendi `Loop`'u olan özel thread.

## Sistemde nerede durur

```
Ansekai backend                        Kura (bu modül)                       Tsunagi / disk
 src/storage/storage.cpp  ---\
 src/storage/routes.cpp   ----+--->  include/kura/store.hpp (Store) -->  Engine  -->  fs::File, Loop, Timer
 src/cache/cache.cpp      ---/                                                         Options::path altındaki dosyalar
 include/ansekai/core/disk.hpp
```

- Kim çağırır: Ansekai backend'inin Storage ve cache modülleri. `storage.cpp` ve `routes.cpp` `kura/kura.hpp`'yi include eder, `core/disk.hpp` `kura/store.hpp`'yi include eder, `cache.cpp` `kura::` kullanır. Backend derlemesi Kura'yı `KURA_DIR` yol değişkeniyle (varsayılan: backend klasörünün yanındaki `../../Kura`) `add_subdirectory` ile ekler. `storage.cpp` onu `kura::Store::open(loop, {.path = path}, ...)` ile açar ve süpürme (sweep) işinde `compact` çağırır.
- Ne çağırır: tüm dosya ve zamanlayıcı işleri için Tsunagi (`Loop`, `Timer`, `fs::File`), SHA-256 için OpenSSL `Crypto`.
- Testler ve benchmark ayrı bir modüldür: bkz. [kura-tests](../kura-tests/README.md).

## Dosyalar

| Dosya | İçinde ne var | Rehberde nerede |
|---|---|---|
| `CMakeLists.txt` | `kura` statik kütüphanesini derler, `TSUNAGI_DIR`, `KURA_SANITIZE`, testler yalnızca top-level ise | [bölüm 1](part-1.md#cmakeliststxt--kura-statik-kütüphanesini-derler) |
| `include/kura/kura.hpp` | şemsiye header, yalnızca `store.hpp`'yi include eder | [bölüm 1](part-1.md#includekurakurahpp--şemsiye-umbrella-header) |
| `include/kura/store.hpp` | genel API: `Error`, `Options`, `ObjectInfo`, `ObjectWriter`, `ObjectReader`, `Store` | [bölüm 1](part-1.md#includekurastorehpp--genel-api) |
| `src/checksum.hpp` | `crc32c`, `Sha256`, `to_hex` bildirimleri | [bölüm 1](part-1.md#srcchecksumhpp--sağlama-toplamı-bildirimleri) |
| `src/checksum.cpp` | CRC-32C (tablo ya da SSE4.2) ve OpenSSL üzerinden SHA-256 | [bölüm 1](part-1.md#srcchecksumcpp--gerçeklemeler) |
| `src/encoding.hpp` | `Encoder` ve `Decoder`: sayı ve metni little-endian bayt olarak yazar/okur | [bölüm 1](part-1.md#srcencodinghpp--sabit-düzende-baytlar) |
| `src/engine.hpp` | özel header: iç struct'lar, `RecordType`, `Engine` sınıfı ve alanları | [bölüm 1 (kısa)](part-1.md#srcenginehpp--motor-türleri-enginecpp-ile-birlikte-oku), [bölüm 2 (tam)](part-2.md#srcenginehpp--özel-başlık-tüm-iç-türler-ve-engine-sınıfı) |
| `src/engine.cpp` | motor: bellekteki indeks, log, snapshot, fsync toplama, segment'ler, upload'lar, compaction | [bölüm 1](part-1.md#srcenginecpp--motor) |
| `src/io.cpp` | `WriterCore`, `ReaderCore`, `ObjectWriter`, `ObjectReader` | [bölüm 2](part-2.md#srciocpp--akış-yazıcısı-ve-okuyucusu) |
| `src/open.cpp` | `OpenTask` ve `Engine::open`: klasörden belleği yeniden kurar | [bölüm 2](part-2.md#srcopencpp--bir-depo-klasörünü-açma) |
| `src/store.cpp` | `Store` (`Engine`'e ince yönlendirici) ve `describe(Error)` | [bölüm 2](part-2.md#srcstorecpp--herkese-açık-store-sınıfı) |

Diğer sayfalar: [bölüm 1](part-1.md) (derleme, genel header, sağlama toplamları, kodlama, motor) ve [bölüm 2](part-2.md) (motor header'ı, io, open, store). Mimari sayfası [src/ARCHITECTURE.tr.md](../../../src/ARCHITECTURE.tr.md). İngilizcesi: [README](../../en/kura-core/README.md).

## Temel kavramlar

1. **Güvenlik sırası.** Chunk'lar önce segment'e gider, sonra bir log kaydı "bu nesne artık var" der, sonra log diske yazıldıktan sonra çağırana cevap verilir. Bundan önce hiçbir şey görünmez ve hiçbir callback çalışmaz.
2. **Belleği tek yer değiştirir.** `Engine::apply`, hem canlı commit'ler hem log oynatma için bellekteki indeksi değiştirir. Yani canlı durum ile oynatılan durum birbirinden ayrılamaz.
3. **Bellek, disk yazması bitmeden önce değişir.** Log yazması kalıcı olarak başarısız olursa motor `broken_` olur ve depo yeniden açılana kadar sonraki her yazma `Error::Io` verir.
4. **Group commit.** Yazmalar, motorun kendi sync thread'inde çalışan ortak fsync turlarını bekler.
5. **Küçük nesneler inline.** `kInlineLimit` (64 KiB) kadar tek chunk'lık bir nesne log kaydının içinde de taşınır; bu yüzden logun tek fsync'i yeter.
6. **Snapshot ve eski loglar.** Snapshot önce `snapshot.tmp`'ye yazılır, `snapshot` adına rename edilir, sonra kapsadığı loglar silinir.
7. **Compaction, bayt kopyalarını kilit altında yapmaz.** Chunk'ları kopyalar, sync eder, tek bir `Relocate` kaydı yazar, sonra boş segment'leri siler.
8. **Mutex altında callback yok.** Her fonksiyon ihtiyacını kopyalar, kilidi bırakır, sonra callback'i çağırır.
9. **Disk formatları sabittir.** `RecordType` numaraları, chunk magic'i ve snapshot düzeni değişmemeli; yenisi için yeni numara ekle.

## Yeni gelen için okuma sırası

1. Bu sayfa, sonra büyük resim için [src/ARCHITECTURE.tr.md](../../../src/ARCHITECTURE.tr.md).
2. Bölüm 1'deki `include/kura/store.hpp`: kullanıcı ne yapabilir ([bağlantı](part-1.md#includekurastorehpp--genel-api)).
3. [Bölüm 2, "Baştan sona nasıl çalışır"](part-2.md#baştan-sona-nasıl-çalışır): açma, yazma, okuma.
4. Bölüm 1'deki `src/encoding.hpp` ve `src/checksum.*`: küçük ve gerisini okumak için gerekli.
5. Bölüm 2'deki `src/engine.hpp` (tüm struct ve alanlar tek yerde).
6. Bölüm 2'deki `src/io.cpp` ve `src/store.cpp`: kullanıcıya bakan yazıcı ve okuyucu.
7. Bölüm 1'deki `src/engine.cpp`: `commit`, `write_log`, `logged`, sync turları, sonra `snapshot` ve `compact`.
8. Bölüm 2'deki `src/open.cpp`: çökme nasıl onarılır.
9. Her iki bölümün sonundaki "Isıran şeyler" kısımları.

## Dikkat isteyen noktalar

- `Engine::list`, `limit` 0 iken ve herhangi bir nesne eşleşirse güvenli değildir (boş vector'de `back()` çağırır). Asla 0 verme.
- İki bölüm chunk magic yazısında ayrışıyor. Değer `0x3148484b`; little-endian bayt olarak `4b 48 48 31`, yani "KHH1" okunur. `engine.cpp` ve `io.cpp` içindeki yorumlar "KKH1" der (yanlış olan yorumdur, değer değil).
- Taşınmış (moved-from) bir `ObjectWriter` ya da `ObjectReader`'ın core'u null'dır ve korunmaz.
