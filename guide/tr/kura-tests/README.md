# kura-tests — modül dizini

## Bu modül nedir

Kura, Ansekai'nin (oyun backend platformunun) nesne deposudur. Nesne; bir anahtar, birkaç bayt, bir içerik türü ve metadata'dır. Nesneler bucket'larda (adı olan üst düzey gruplar) durur. Kura, Tsunagi üzerine kuruludur. Tsunagi, io_uring tabanlı ağ ve dosya motorudur. `Loop`, tek bir olay döngüsüdür: callback çalıştıran tek bir thread.

`kura-tests`, Kura'yı kontrol eden ve ölçen her şeydir:

- `Kura/tests/`: yedi test programı (`checksum_test`, `store_test`, `walk_test`, `record_test`, `crash_test`, `disk_full_test`, `power_test`), küçük ortak test araç takımı (`support.hpp`, `support.cpp`), CMake dosyası ve elektrik kesintisini taklit edebilen sahte dosya sistemi `powercut/powercut_fs.cpp`.
- `Kura/benchmarks/store_bench.cpp`: gerçek diskte hız ölçümü. Kendiliğinden çalışmaz.

Test framework'ü yoktur. Projenin kendi çok küçük düzeni var: `KURA_TEST(name)` bir fonksiyonu kaydeder, `KURA_CHECK(cond)` koşul yanlışsa programı durdurur (abort), `support.cpp` içindeki `main` hepsini çalıştırır. Bir kaynak dosya = bir çalıştırılabilir dosya = bir CTest testi.

## Sistemde nerede durur

```
 Ansekai backend (src/storage/*)  --->  Kura kütüphanesi (kura, src/*.cpp)  --->  Tsunagi Loop / dosyalar
                                              ^
                       testler + benchmark ---+   (kura/kura.hpp açık API'sini çağırırlar,
                                                    ayrıca iki özel header: engine.hpp, checksum.hpp, chunk.hpp)
```

- Bu modülü kim çağırır: üretimde kimse. CTest (`ctest`) testleri çalıştırır; `store_bench`'i insan elle çalıştırır.
- Ne çağırır: Kura açık API'si (`Store::open`, `put_bytes`, `get`, `list`, `compact`, `snapshot` ...), özel `kura::detail::crc32c`, `Sha256`, `failing_syncs`, Tsunagi `Loop` ve `Timer`; elektrik testi için de `fusermount3` ve `mountpoint` sistem araçları.
- Kök `Kura/CMakeLists.txt`, `tests/` ve `store_bench`'i yalnızca Kura en üst proje ise ekler.

## Dosyalar

| Dosya | İçinde ne var | Ayrıntı |
|---|---|---|
| `Kura/tests/CMakeLists.txt` | `kura_add_test` fonksiyonu, isteğe bağlı FUSE bloğu | [bölüm 1](part-1.md#kuratestscmakeliststxt--her-testi-ve-isteğe-bağlı-fuse-testini-derler) |
| `Kura/tests/support.hpp` | `KURA_CHECK`, `KURA_TEST`, `TempFolder`, `drive`, `wait<>`, `open_store`, `put`, `read`, `pattern` | [bölüm 1](part-1.md#kuratestssupporthpp--küçük-test-araç-takımı-bildirimler-ve-şablonlar) |
| `Kura/tests/support.cpp` | araç takımının gerçekleştirimi ve her test ikilisinin `main` fonksiyonu | [bölüm 1](part-1.md#kuratestssupportcpp--her-test-ikilisinin-gerçekleştirimi-ve-main-fonksiyonu) |
| `Kura/tests/checksum_test.cpp` | CRC32C ve SHA-256 testleri | [bölüm 1](part-1.md#kuratestschecksum_testcpp--crc32c-ve-sha-256-testleri) |
| `Kura/tests/store_test.cpp` | deponun 30 davranış testi | [bölüm 1](part-1.md#kuratestsstore_testcpp--deponun-ana-davranış-testleri) |
| `Kura/tests/walk_test.cpp` | bir snapshot'ın ya da compaction'ın ortasındaki değişiklikler | [bölüm 1](part-1.md#kuratestswalk_testcpp--bir-snapshotın-ya-da-compactionın-ortasında-değişen-bir-depo) |
| `Kura/tests/record_test.cpp` | hiçbir deponun yazmadığı kayıtları olan loglar | [bölüm 1](part-1.md#kuratestsrecord_testcpp--hiçbir-deponun-yazmadığı-kayıtları-olan-loglar) |
| `Kura/tests/crash_test.cpp` | `kill -9` sonrası kalıcılık testi | [bölüm 1](part-1.md#kuratestscrash_testcpp--cevabı-verilmiş-yazmalar-kill--9-sonrası-da-kalır) |
| `Kura/tests/disk_full_test.cpp` | `RLIMIT_FSIZE` ile dolu disk testi | [bölüm 1](part-1.md#kuratestsdisk_full_testcpp--dolu-bir-disk-yer-açılana-kadar-değişiklikleri-tutar) |
| `Kura/tests/power_test.cpp` | elektrik kesintisi ve başarısız fsync testleri (FUSE gerekir) | [bölüm 1](part-1.md#kuratestspower_testcpp--elektrik-kesintisi-ve-başarısız-fsync-testleri-fuse-gerekir) |
| `Kura/tests/powercut/powercut_fs.cpp` | fsync edilmemiş veriyi unutan FUSE dosya sistemi | [bölüm 1](part-1.md#kuratestspowercutpowercut_fscpp--unutan-sahte-dosya-sistemi-fuse-programı) |
| `Kura/benchmarks/store_bench.cpp` | hız ölçümü | [bölüm 1](part-1.md#kurabenchmarksstore_benchcpp--bir-depoyu-gerçek-diskte-ölçer) |

Bölüm 1'de ayrıca: [ayarlar ve sınırlar](part-1.md#ayarlar-sabitler-ve-sınırlar), [ısıran şeyler](part-1.md#isıran-şeyler), [nasıl değiştirilir](part-1.md#nasıl-değiştirilir).

Modülün mimarisi: [Kura/tests/ARCHITECTURE.tr.md](../../../tests/ARCHITECTURE.tr.md). İngilizce: [README](../../en/kura-tests/README.md).

## Temel kavramlar

- Cevabı verilmiş yazma (acknowledged write): callback'i başarı dediği yazma. Kura, böyle bir yazmanın çökmeden sonra da kalacağına söz verir.
- Chunk: tek bir sağlama toplamı (CRC32C) olan birim. Segment: `data/NNNNNNNN.seg` veri dosyası. Log: `log/*.log`, her değişikliğin kaydı. Snapshot: bellekteki dizinin kaydedilmiş kopyası.
- Niyet satırı (intent): test çocuğu bir çağrıdan önce pipe'a `I key version` yazar. Böylece cevap satırı yoksa bile çağrı bitmiş olabilir diye ebeveyn bilir. O anahtar "emin değil" sayılır: eski ya da yeni durum, ikisi de kabul.
- `kill -9` (süreç çökmesi) sayfa önbelleğini kaybettirmez. Elektrik kesintisi kaybettirir. `power_test` bu yüzden var.
- FUSE: kullanıcı alanında çalışan dosya sistemi. `powercut_fs` her şeyi bellekte tutar; state klasörüne yalnızca fsync edileni, artı kalanın rastgele bir kısmını yazar.
- `wait<>` ve `drive`: callback'li kodu testlerde düz, alt alta okunan koda çevirir.

## Yeni gelen için okuma sırası

1. Bu `README`, sonra [bölüm 1](part-1.md) içinde "Bu bölüm nedir" ve "Baştan sona nasıl çalışır".
2. `support.hpp` ve `support.cpp`: her yerde kullanılan araç takımı.
3. `checksum_test.cpp`: en basit test.
4. `store_test.cpp`: Kura'nın sözleri, kural başına bir test.
5. `walk_test.cpp` ve `record_test.cpp`, `crash_test.cpp`, sonra `disk_full_test.cpp`.
6. `powercut_fs.cpp` ve `power_test.cpp`: en zor kısım.
7. `store_bench.cpp`, "Isıran şeyler", sonra [ARCHITECTURE.tr.md](../../../tests/ARCHITECTURE.tr.md).
