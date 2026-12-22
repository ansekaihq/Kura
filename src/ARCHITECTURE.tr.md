# Kura core mimarisi

Kura, Ansekai'nin (oyun backend platformunun) nesne deposudur. Tsunagi üzerine kurulu bir C++23 statik kütüphanedir (Tsunagi, io_uring tabanlı ağ ve dosya motorudur; `Loop`, tek thread üzerindeki bir olay döngüsüdür). Nesneleri tek bir diskte bucket'larda tutar. Fonksiyon bazında ayrıntı: [bölüm 1](../guide/tr/kura-core/part-1.md) ve [bölüm 2](../guide/tr/kura-core/part-2.md). Dizin: [README](../guide/tr/kura-core/README.md). Testler: [tests/ARCHITECTURE.tr.md](../tests/ARCHITECTURE.tr.md). İngilizcesi: [ARCHITECTURE.md](ARCHITECTURE.md).

## Parçalar ve birbirleriyle konuşmaları

```
 çağıran (Ansekai storage.cpp, routes.cpp, cache.cpp)
        |  her çağrı bir Loop ve bir callback alır
        v
  store.cpp   Store      ince yönlendirici, describe(Error)
        |
        v
  engine.cpp  Engine  <---- engine.hpp (struct'lar, RecordType, alanlar)
   |  |  |  \
   |  |  |   '--> open.cpp   Engine::open + OpenTask (başlangıçta belleği kurar)
   |  |  '------> io.cpp     WriterCore / ReaderCore (bayt akıtır)
   |  '---------> checksum.* crc32c, Sha256   encoding.hpp Encoder/Decoder
   v
  Tsunagi: Loop, Timer, fs::File   -->  <path>/data/*.seg, log/*.log, snapshot
        ^
  sync thread (kendi Loop'u, 64 giriş, saatlik boş Timer) fsync turlarını çalıştırır
```

- `Store`, tek bir `shared_ptr<detail::Engine>` tutar. Yazıcılar ve okuyucular, motora geri işaret eden bir `WriterCore` ya da `ReaderCore` tutar.
- Genel header `include/kura/store.hpp`, `detail` türlerini yalnızca ileri bildirir; kullanıcı iç yapıyı görmez.
- `CMakeLists.txt` `src/*.cpp` dosyalarını glob ile toplar, `tsunagi`'yi public, OpenSSL `Crypto`'yu private bağlar.

## Ana veri akışları

Küçük nesne put'u (tek chunk, en fazla `kInlineLimit`, parça değil):

```
ObjectWriter::write -> chunk bellekte dolar, Sha256 güncellenir
ObjectWriter::finish -> WriterCore::flush
     Engine::allocate (güncel segment'te yer, Lease)
     chunk'ı (12 bayt başlık + bayt) segment'e yaz
     Engine::mark_written
  -> Engine::commit_put -> Engine::commit
       [kilit] check -> ++sequence -> apply (bellek) -> kaydı çerçevele -> log'ta yer ayır [kilit açık]
     write_log (kayıt sabit offset'ine)
     logged -> request_log_sync -> sync thread: run_log_sync -> sync_all -> finish_sync
  -> callback(ObjectInfo)  (çağıranın loop'unda, run_on ile)
  -> maybe_snapshot
```

Büyük nesne: önce chunk'lar yazılır, sonra `sync_data` segment fsync'ini bekler, ancak sonra `Put` kaydı commit edilir.

Okuma:

```
Store::get -> Engine::get [kilit] info, chunk listesi, her Segment'e shared_ptr kopyala; aralığı denetle
ObjectReader::read -> chunk'ı bul (starts üstünde upper_bound) -> chunk'ın TAMAMINI oku -> boyut ve crc32c denetle
                   -> önbelleğe al -> baytları kopyala -> sayıyı cevapla (0 = son)
```

Başlangıçta ya da çökmeden sonra açma:

```
Store::open -> Engine::open (Options denetimi)
  OpenTask: make_folders -> open_folders -> list (snapshot.tmp'yi sil)
         -> open_segments -> read_snapshot (decode_snapshot) -> read_logs (replay -> apply)
         -> repair (inline chunk'ları yeniden yaz) -> sync_repaired -> start_log (yeni boş log)
  -> callback(Store)
```

Snapshot:

```
snapshot: open_log (yeni log) -> [kilit] encode_snapshot -> sync_data -> snapshot.tmp yaz + fsync
          -> snapshot adına rename -> kök klasörü fsync -> kapsanan eski logları sil
```

Compaction:

```
compact -> choose (live < size * live_below olan segment'ler) -> her canlı chunk'ı kopyala (CRC denetle)
        -> point: sync_data, tek Relocate kaydı -> drop: boş segment'leri sil -> remove: unlink, data klasörünü fsync
```

Multipart: `begin_upload` (BeginUpload) -> `put_part` yazıcıları (PutPart) -> `complete_upload` (CompleteUpload: chunk listeleri birleşir, bayt kopyalanmaz) ya da `abort_upload` (AbortUpload).

## Durum nerede yaşar

- Bellek (hepsi `Engine::mutex_` ile korunur): `buckets_` (bucket'tan anahtara `Object`), `uploads_`, `changes_` (replikalar için geçmiş) ve `changes_floor_`, `sequence_`, `size`, `live`, `upload_refs`, `leases` ile `segments_`, `logs_`, sync durumları `data_sync_` ve `log_sync_`, `log_writes_` ve bayraklar `broken_`, `stalled_`, `compacting_`, `snapshotting_`, `replaying_`.
- `Options::path` altındaki dosyalar: `data/%08x.seg` (chunk'lar), `log/%016x.log` (kayıtlar), `snapshot` (ve geçici `snapshot.tmp`). Kök, `data` ve `log` klasörleri, yeni dosya adlarını fsync etmek için açık tutulur.
- Veritabanı: yok. Log ve snapshot veritabanıdır.
- Değişmemesi gereken disk formatları: `RecordType` numaraları (1 ile 10), chunk magic `0x3148484b`, `kSnapshotMagic`, `kSnapshotVersion` (1). Log kaydı: `u32` gövde uzunluğu, gövdenin `u32` CRC-32C'si, gövde = tür baytı + `u64` sequence + yük. Sayılar little endian.
- Yazıcılar ve okuyucular, bekleyen chunk'larını ya da tek önbellek chunk'ını bellekte tutar (her biri yaklaşık `chunk_size`).

## Thread'ler ve kilitler

- Her thread `Store`'u kendi `Loop`'u ile çağırabilir. Callback'ler, verilen loop'a geri döner. Yazıcı ve okuyucular, yapıldıkları loop'a aittir ve aynı anda tek çağrıya izin verir (aksi halde `Error::Busy`).
- Motor durumunu tek bir mutex, `mutex_`, korur. Kural: onun altında callback ve dosya çağrısı çalışmaz; kod ihtiyacını kopyalar, kilidi açar, sonra dışarı çağırır.
- Motor, yapıcısında tek bir sync thread başlatır. Kendi `Loop`'u ve saatlik boş bir `Timer`'ı vardır (yalnızca post edilmiş iş `run()`'ı ayakta tutmaz). Fsync turları orada çalışır; böylece durmuş bir çağıran loop, diğer loop'ların bekleyenlerini cevapsız bırakamaz. Bekleyenlere kendi loop'larında `run_on` ile cevap verilir.
- Yıkıcı, sync loop'a `stop` post eder ve join eder. Son sahip sync thread'inin kendi üzerindeki bir callback ise detach eder.
- Güvenlik sırası: segment veri fsync'i log kaydından önce (inline nesneler hariç), log fsync'i cevaptan önce, dosya oluşturma/silmeden sonra klasör fsync'i.
- Her `Lease`, bir yazıcının bitmemiş chunk'ları orada durduğu sürece o segment'i compaction'dan uzak tutar.

## Nasıl bozulur ve nasıl toparlanır

- Çökme ya da elektrik kesintisi: `Engine::open` snapshot'ı okur, logları sırayla oynatır ve ilk yırtık kayıtta (kötü uzunluk ya da CRC) durur. Yırtık kuyruk kalır; yeni kayıtlar yeni bir loga gider.
- Inline chunk'lar: oynatma `Repair` kayıtlarını toplar ve `OpenTask::repair` bunları geri yazar, çünkü segment onları kaybetmiş olabilir.
- Log yazma hatası (örneğin dolu disk): aynı kayıt aynı offset'e en çok `kLogTries` (60) kez, birer saniye arayla (`kLogRetryEvery`) yeniden denenir. Bu sırada yeni commit'ler reddedilir (`stalled_`, `Error::Io`). Sonra `broken_` olur.
- fsync hatası: `broken_` hemen olur, tüm bekleyenler `Error::Io` alır. Başarısız bir fsync'ten sonra bir sonrakisi çekirdeğin düşürdüğü sayfalar için "tamam" diyebilir; bu yüzden yeni bir söz verilmez. Yalnızca yeniden açmak düzeltir.
- Çözülemeyen snapshot, açmayı `Error::Corrupt` ile durdurur.
- Okumada kötü chunk CRC'si `Error::Corrupt` verir. Compaction, CRC'si tutmayan chunk'ı yerinde bırakır.
- Düşürülmüş (drop) bir yazıcı ya da okuyucu sessizdir: callback gelmez. Yazılmış baytları çöp olur, compaction geri alır.
- Bir segment'i tutan okuyucu, compaction dosyayı silse bile okumaya devam eder.

## Güvenlik sınırları

- Kura, hangi bucket'a kimin dokunabileceği konusunda çağırana güvenir (Kura içinde hesap ya da izin yok). Yalnızca girdinin biçimini denetler: bucket adları (`a-z 0-9 . -` ile 3 ile 63 karakter, `.` ya da `-` ile başlayıp bitmeyen), anahtarlar (1 ile 1024 bayt, NUL yok), metadata (toplam en çok 2048 bayt), parça numaraları, aralıklar (taşmaya karşı güvenli denetimle), nesne boyutu (`max_object_size`).
- Diskten gelen hiçbir şeye güvenmez: her chunk, kayıt ve snapshot bir CRC-32C taşır; kötü olan `Corrupt` verir ya da oynatmayı bitirir.
- Upload id'leri, `std::random_device`'tan 16 rastgele bayttır ve 32 hex karakter olarak yazılır.
- Dosyalar `exclusive` ile oluşturulur; var olan dosya hiç yeniden kullanılmaz. Klasörlerdeki garip adlı dosyalar yok sayılır (`file_number`).
- (unclear: SHA-256 etag içerik adlandırma içindir, güvenlik denetimi için değil; kodda onu sır sayan bir yer yok.)

## Performans sınırları

- Açık her yazıcının belleği yaklaşık `chunk_size` kadardır (varsayılan 1 MiB). Okuma her zaman tüm chunk'ı yükler, çünkü CRC hepsini kapsar.
- Group commit: bir yığın yazma tek fsync öder. Küçük nesneler iki yerine logun tek fsync'ini ister.
- `crc32c`, x86-64'te CPU destekliyorsa SSE4.2 kullanır, yoksa tablo (slicing by 8).
- `stats()` ve `choose()` kilit altında her nesneyi gezer; çok büyük depolarda yavaştır.
- İndeksin tamamı bellekte durur. Log oynatma süresi logla büyür; log `snapshot_after` (varsayılan 64 MiB, inline baytlar `kInlineWeight` ile 1/16 sayılır) ile sınırlıdır.
- Replika geçmişi `kept_changes` (100000) ile sınırlıdır; daha eskisini isteyen `Error::TooOld` alır.
- Varsayılanlar: `segment_size` 1 GiB, `max_object_size` 64 GiB.

## Nasıl test edilir

Testler `tests/` içindedir ve [tests/ARCHITECTURE.tr.md](../tests/ARCHITECTURE.tr.md) içinde anlatılır.

- `tests/checksum_test.cpp`: `crc32c` ve `Sha256`, standart değerlere karşı.
- `tests/store_test.cpp`: API (bucket'lar, nesneler, akış, upload'lar, listeleme, yeniden başlatma, changes, bozulma, yırtık log, compaction, düşürülen yazıcılar, çok loop, duran loop'lar, kayıp segment, segment numaraları, başarısız fsync, yabancı dosyalar).
- `tests/crash_test.cpp`: `acknowledged_writes_survive_kill_9`.
- `tests/disk_full_test.cpp`: `a_full_disk_holds_changes_until_it_has_room`.
- `tests/power_test.cpp`: FUSE dosya sistemiyle elektrik kesintileri ve başarısız fsync.
- `benchmarks/store_bench.cpp`: gerçek diskte hız, elle çalıştırılır.
- `KURA_SANITIZE` ile sanitizer derlemesi vardır.

## Nasıl eklenir ya da değiştirilir

- Yeni genel fonksiyon: `include/kura/store.hpp`'de bildir, mantığı `Engine`'de yaz (`src/engine.hpp`, `src/engine.cpp`), `src/store.cpp`'ye yönlendirici ekle. Veri değiştiriyorsa `Engine::commit` üzerinden geç.
- Yeni log kayıt türü: `RecordType`'a sıradaki numarayla (11) değer ekle, `Engine::apply`'da işle, replikalar görecekse `remember` çağır, `count_chunks`'ı doğru tut, yalnızca durum gerektiriyorsa snapshot'a ekle. `tests/store_test.cpp`'de test ve bir çökme testi ekle. Eski depolar hâlâ açılmalı.
- Yeni hata: `enum class Error`'un sonuna ekle ve `describe`'a (`src/store.cpp`) case ekle.
- Yeni seçenek: `Options`'a varsayılanla alan ekle, kuralı varsa `Engine::open`'da (`src/open.cpp`) denetle, `options_` üzerinden oku.
- Snapshot düzenini değiştirme: `kSnapshotVersion`'ı artır, `encode_snapshot` ve `decode_snapshot`'ı birlikte düzenle, eski depoların nasıl taşınacağına karar ver.
- Hangi segment'lerin compact edileceğini değiştirme: yalnızca `Engine::choose`'u düzenle.
- Açmaya yeni adım: `OpenTask`'a metot ekle, önceki adımdan çağır, hatada `fail(...)` kullan, motor durumuna dokunurken `mutex_` al.
- `mutex_` altında asla callback çalıştırma. `engine.cpp` ve `io.cpp` içindeki `kChunkMagic`'i birlikte değiştir, ya da hiç değiştirme. `list` için asla `limit` 0 verme.
