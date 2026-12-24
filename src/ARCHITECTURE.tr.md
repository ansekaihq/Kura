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
   |  '---------> chunk.*    başlık ve blok checksum'ları   checksum.* crc32c, Sha256   encoding.hpp Encoder/Decoder
   v
  Tsunagi: Loop, Timer, fs::File   -->  <path>/data/*.seg, log/*.log, snapshot
        ^
  syncer_ ve keeper_ (worker.*: her biri kendi Loop'u olan bir thread, 64 giriş, saatlik boş Timer):
  ilki fsync turlarını çalıştırır, ikincisi snapshot'ları yazar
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
Store::get -> Engine::get [kilit] paylaşılan nesneyi al [kilit açık] aralığı ve boyutları denetle [kilit] aralığın segment'lerini tut
ObjectReader::read -> konumun chunk'ı -> yarısından fazlası isteniyor: chunk'ın TAMAMINI oku, crc32c denetle
                                      -> küçük bir kısım: arkasındaki blok checksum'larını, sonra yalnızca dokunduğu 16 KiB'lık blokları oku
                   -> önbelleğe al -> baytları kopyala -> sayıyı cevapla (0 = son)
```

Başlangıçta ya da çökmeden sonra açma:

```
Store::open -> Engine::open (Options denetimi)
  OpenTask: make_folders -> open_folders -> list (snapshot.tmp'yi sil)
         -> open_segments -> read_snapshot (decode_snapshot)
         -> read_logs, her log için: replay -> apply, sonra repair (inline chunk'larını yeniden yaz)
         -> sync_repaired -> start_log (yeni boş log)
  -> callback(Store)
```

Snapshot:

```
snapshot (keeper'da): open_log (yeni log) -> son sequence'ı not et -> upload'lar, sonra nesnelerin üzerinde bir gezinti,
          kilit altında her seferinde 256 nesne, kilitsiz encode -> 1 MiB'lık parçalarla snapshot.tmp
          -> sync_data + request_log_sync (gezintinin görmüş olabileceği her değişiklik diskte) -> fsync
          -> snapshot adına rename -> kök klasörü fsync -> kapsanan eski logları sil
```

Dosya tek bir anın resmi değildir: gezinti sırasında gelen değişikliklerin bir kısmını içerir, bir kısmını kaçırır. Başlangıcından beri olan log hepsini getirir ve dosyada zaten olan bir değişikliğe rastlayan bir replay aynı bellekte biter.

Compaction:

```
compact -> upload_lifetime'dan eski upload'ları unut -> choose (live < size * live_below, en boş olan önce)
        -> walk (chunk'larını her seferinde birkaç nesneye bakarak bul)
        -> her segment için: kopyalar diske sığar mı -> en çok 1024 chunk ya da 32 MiB kopyala (CRC denetle)
              -> sync_data, tek Relocate kaydı -> sonraki parti
              -> drop: log diske ulaşana kadar bekle, segment'i unlink et
        -> data klasörünü fsync
```

Multipart: `begin_upload` (BeginUpload) -> `put_part` yazıcıları (PutPart) -> `complete_upload` (CompleteUpload: chunk listeleri birleşir, bayt kopyalanmaz) ya da `abort_upload` (AbortUpload).

## Durum nerede yaşar

- Bellek (hepsi `Engine::mutex_` ile korunur): `buckets_` (bucket'tan anahtara `shared_ptr<const Object>`), `uploads_`, `changes_` (replikalar için geçmiş) ve `changes_floor_`, `object_count_` ve `object_bytes_`, `sequence_`, `size`, `live`, `upload_refs`, `leases` ile `segments_`, `logs_`, sync durumları `data_sync_` ve `log_sync_`, `log_writes_` ve bayraklar `broken_`, `stalled_`, `compacting_`, `snapshotting_`, `replaying_`.
- `Options::path` altındaki dosyalar: `data/%08x.seg` (chunk'lar), `log/%016x.log` (kayıtlar), `snapshot` (ve geçici `snapshot.tmp`). Kök, `data` ve `log` klasörleri, yeni dosya adlarını fsync etmek için açık tutulur.
- Veritabanı: yok. Log ve snapshot veritabanıdır.
- Değişmemesi gereken disk formatları: `RecordType` numaraları (1 ile 10), chunk magic `0x3148484b`, 64 KiB'ın üstündeki bir chunk'ın arkasındaki blok checksum'ları (magic `0x4248484b`, isteğe bağlı: bunlar yoksa okuyucu bütün chunk'ı okur), `kSnapshotMagic`, `kSnapshotVersion` (1). Bir snapshot bir bucket'ı birçok kez, her seferinde birkaç nesnesiyle anabilir. Log kaydı: `u32` gövde uzunluğu, gövdenin `u32` CRC-32C'si, gövde = tür baytı + `u64` sequence + yük. Sayılar little endian.
- Bir yazıcı bekleyen chunk'ını tutar; bellek baytlar geldikçe, en çok `chunk_size` kadar alınır. Bir okuyucu tek bir chunk'ın baytlarını, aralığı onlara ihtiyaç duymayana kadar tutar.

## Thread'ler ve kilitler

- Her thread `Store`'u kendi `Loop`'u ile çağırabilir. Callback'ler, verilen loop'a geri döner. Yazıcı ve okuyucular, yapıldıkları loop'a aittir ve aynı anda tek çağrıya izin verir (aksi halde `Error::Busy`).
- Motor durumunu tek bir mutex, `mutex_`, korur. Kural: onun altında callback ve dosya çağrısı çalışmaz; kod ihtiyacını kopyalar, kilidi açar, sonra dışarı çağırır. Bütün nesnelerin üzerinden geçen bir gezinti de onun altında çalışmaz: `next_objects` her seferinde 256 tane alır. Bellekteki nesneler hiç değişmez, yeni sürüm eskisinin yerini alır; bu yüzden elinde bir tane tutan kod onu kilitsiz okur.
- Motor, yapıcısında iki thread başlatır (`Worker`, her birinin kendi `Loop`'u ve saatlik boş bir `Timer`'ı vardır; yalnızca post edilmiş iş `run()`'ı ayakta tutmaz). `syncer_` fsync turlarını çalıştırır; böylece durmuş bir çağıran loop, diğer loop'ların bekleyenlerini cevapsız bırakamaz. `keeper_` snapshot'ları yazar; onu başlatan commit beklemez. Başarısız log kayıtlarını da o yeniden dener. Bekleyenlere kendi loop'larında `run_on` ile cevap verilir, bir loop callback'leri gelene kadar yaşamalıdır.
- `Store::~Store` keeper'ı bitirir (`Engine::close`) ve yer bekleyen bir kayıttan vazgeçer: ondan sonra depo klasörde kendi kendine hiçbir iş yapmaz ve başka bir depo onu hemen açabilir. Hâlâ açık olan yazıcılar motoru tutar ve bitirebilir. Bir `Worker`, kernel'de ona ait bir şey kalmayana kadar loop'unu döndürür, sonra join eder. Son sahip o thread'in kendi üzerindeki bir fonksiyonsa detach eder.
- Güvenlik sırası: segment veri fsync'i log kaydından önce (inline nesneler hariç), log fsync'i cevaptan önce, dosya oluşturma/silmeden sonra klasör fsync'i. Bir segment ancak son baytlarını bırakan kayıt diske ulaştıktan sonra unlink edilir.
- Her `Lease`, bir yazıcının bitmemiş chunk'ları orada durduğu sürece o segment'i compaction'dan uzak tutar.

## Nasıl bozulur ve nasıl toparlanır

- Çökme ya da elektrik kesintisi: `Engine::open` snapshot'ı okur, logları sırayla oynatır ve ilk yırtık kayıtta (kötü uzunluk ya da CRC) durur. Yırtık kuyruk kalır; yeni kayıtlar yeni bir loga gider. Kayıtların numaraları bir logdan sonrakine boşluksuz gider, bu yüzden bir logun sonunda eksik olan kayıtlar sonraki logda fark edilir (`Engine::count_hole`) ve `unread_records` içinde sayılır.
- Inline chunk'lar: oynatma `Repair` kayıtlarını toplar ve `OpenTask::repair` bunları geri yazar, çünkü segment onları kaybetmiş olabilir.
- Log yazma hatası (örneğin dolu disk): aynı kayıt aynı offset'te birer saniye arayla (`kLogRetryEvery`) yeniden denenir. Bu sırada yeni commit'ler reddedilir (`stalled_`, `Error::Io`). `log_tries` (60) denemeden sonra çağıran ve kaydın arkasındaki herkes `Error::NoSpace` alır. Yer yoksa denemeler sürer ve yer açılınca depo yeniden değişiklik alır. Başka türden bir hata o zaman `broken_` yapar.
- Disk dolmadan önce: yeni nesneler, `keep_free` hâlâ boşken `Error::NoSpace` ile durur. Yeni şeylerin kayıtları bunun yarısını, snapshot ve compaction dörtte üçünü, silmeler tamamını kullanabilir.
- Başarısız bir snapshot `snapshot.tmp`'sini siler, eski loglar kalır ve sonraki bir dakika bekler.
- fsync hatası: `broken_` hemen olur, tüm bekleyenler `Error::Io` alır. Başarısız bir fsync'ten sonra bir sonrakisi çekirdeğin düşürdüğü sayfalar için "tamam" diyebilir; bu yüzden yeni bir söz verilmez. Yalnızca yeniden açmak düzeltir.
- Çözülemeyen bir snapshot ya da sağlam olup hiçbir deponun yazmış olamayacağı bir log kaydı, açmayı `Error::Corrupt` ile durdurur.
- Okumada kötü chunk CRC'si `Error::Corrupt` verir; boyutu chunk'larına uymayan ya da chunk'ı segment'inin ötesinde biten bir nesne de öyle. Compaction, CRC'si tutmayan chunk'ı yerinde bırakır.
- Düşürülmüş (drop) bir yazıcı ya da okuyucu sessizdir: callback gelmez. Yazılmış baytları çöp olur, compaction geri alır.
- Bir segment'i tutan okuyucu, compaction dosyayı silse bile okumaya devam eder.

## Güvenlik sınırları

- Kura, hangi bucket'a kimin dokunabileceği konusunda çağırana güvenir (Kura içinde hesap ya da izin yok). Yalnızca girdinin biçimini denetler: bucket adları (`a-z 0-9 . -` ile 3 ile 63 karakter, `.` ya da `-` ile başlayıp bitmeyen), anahtarlar (1 ile 1024 bayt, NUL yok), metadata (toplam en çok 2048 bayt), parça numaraları, aralıklar (taşmaya karşı güvenli denetimle), nesne boyutu (`max_object_size`).
- Diskten gelen hiçbir şeye güvenmez: her chunk, kayıt ve snapshot bir CRC-32C taşır; kötü olan `Corrupt` verir ya da oynatmayı bitirir. Bir kaydın söylediği de denetlenir (uzunluklar, chunk yerleri) ve segment'inin sahip olamayacağı bir uzunluk için bellek ayrılmaz.
- Upload id'leri, `std::random_device`'tan 16 rastgele bayttır ve 32 hex karakter olarak yazılır. Bir upload'a yazma hakkını tek başına id verir; `find_upload` çağırana hangi bucket'a ve key'e ait olduğunu söyler.
- Sınırlar: `max_buckets`, `max_uploads`, `upload_lifetime`, 10000 parça, parçalar birlikte `max_object_size`, bir sayfada 10000 girdi.
- Dosyalar `exclusive` ile oluşturulur; var olan dosya hiç yeniden kullanılmaz. Deponun dosyaları `no_follow` ile açılır, klasörlerindeki symlink'ler ve garip adlar yok sayılır (`list_files`). Yalnızca `path`, `data` ve `log` klasörlerinin kendisi symlink olabilir.
- (unclear: SHA-256 etag içerik adlandırma içindir, güvenlik denetimi için değil; kodda onu sır sayan bir yer yok.)

## Performans sınırları

- Açık her yazıcının belleği baytlarıyla yaklaşık `chunk_size`'a (varsayılan 1 MiB) kadar büyür. Bir chunk'ın çoğunu okumak tamamını tek CRC altında yükler, küçük bir aralık dokunduğu 16 KiB'lık blokları yükler. 64 KiB'a kadar olan ve eski bir sürümün yazdığı chunk'lar her zaman bütün okunur.
- Group commit: bir yığın yazma tek fsync öder. Küçük nesneler iki yerine logun tek fsync'ini ister.
- `crc32c`, x86-64'te CPU destekliyorsa SSE4.2 kullanır, yoksa tablo (slicing by 8).
- Snapshot ve compaction her nesneyi gezer ama kilidi her seferinde 256 tanesi için tutar. 300000 nesneyle başka bir thread en çok 2-4 ms bekler.
- İndeksin tamamı bellekte durur. Log oynatma süresi logla büyür; log `snapshot_after` (varsayılan 64 MiB, inline baytlar `kInlineWeight` ile 1/16 sayılır) ile sınırlıdır.
- Replika geçmişi `kept_changes` (100000) ve 32 MiB ad ile sınırlıdır; daha eskisini isteyen `Error::TooOld` alır.
- Varsayılanlar: `segment_size` 1 GiB, `max_object_size` 64 GiB.

## Nasıl test edilir

Testler `tests/` içindedir ve [tests/ARCHITECTURE.tr.md](../tests/ARCHITECTURE.tr.md) içinde anlatılır.

- `tests/checksum_test.cpp`: `crc32c` ve `Sha256`, standart değerlere karşı.
- `tests/store_test.cpp`: API (bucket'lar, nesneler, akış, aralıklar, upload'lar ve sınırları, listeleme, yeniden başlatma, changes, bozulma, yırtık log, compaction, düşürülen yazıcılar, çok loop, duran loop'lar, kayıp segment, segment numaraları, başarısız fsync, yabancı dosyalar ve symlink'ler).
- `tests/walk_test.cpp`: adımları arasında depo değişirken snapshot ve compaction, ortasından alınan çökme kopyaları, snapshot sırasında bırakılan bir depo.
- `tests/record_test.cpp`: hiçbir deponun yazmadığı kayıtları olan loglar, rastgele değiştirilmiş kayıtlar, bozuk bir kaydın arkasındakiler ve iki log arasında eksik olanlar.
- `tests/crash_test.cpp`: `kill -9`, tek tek çağrılarla ve snapshot'lar sırasında havada birçok çağrıyla.
- `tests/disk_full_test.cpp`: bir süre ve uzun süre dolu kalan bir disk, yedek alan, az yerle compaction, logu bekleyen bir segment.
- `tests/power_test.cpp`: FUSE dosya sistemiyle elektrik kesintileri ve başarısız fsync.
- `benchmarks/store_bench.cpp`: gerçek diskte hız, elle çalıştırılır.
- `KURA_SANITIZE` ile address ve undefined behavior sanitizer derlemesi, `-DCMAKE_CXX_FLAGS=-fsanitize=thread` ile thread sanitizer derlemesi vardır.

## Nasıl eklenir ya da değiştirilir

- Yeni genel fonksiyon: `include/kura/store.hpp`'de bildir, mantığı `Engine`'de yaz (`src/engine.hpp`, `src/engine.cpp`), `src/store.cpp`'ye yönlendirici ekle. Veri değiştiriyorsa `Engine::commit` üzerinden geç.
- Yeni log kayıt türü: `RecordType`'a sıradaki numarayla (11) değer ekle, `Engine::apply`'da işle (çözdüğünü denetle ve iki kez uygulamanın aynı bellekte bittiğinden emin ol: bir snapshot değişikliğini zaten içerebilir), replikalar görecekse `remember` çağır, `count_chunks`'ı doğru tut, yalnızca durum gerektiriyorsa snapshot'a ekle. `tests/store_test.cpp` ve `tests/walk_test.cpp`'de test ve bir çökme testi ekle. Eski depolar hâlâ açılmalı.
- Yeni hata: `enum class Error`'un sonuna ekle ve `describe`'a (`src/store.cpp`) case ekle.
- Yeni seçenek: `Options`'a varsayılanla alan ekle, kuralı varsa `Engine::open`'da (`src/open.cpp`) denetle, `options_` üzerinden oku.
- Snapshot düzenini değiştirme: `kSnapshotVersion`'ı artır, `SnapshotTask` ve `decode_snapshot`'ı birlikte düzenle, eski sürümü okunur tut ve eski bir Kura'nın yenisini açamayacağını unutma.
- Hangi segment'lerin compact edileceğini değiştirme: yalnızca `CompactTask::choose`'u düzenle.
- Açmaya yeni adım: `OpenTask`'a metot ekle, önceki adımdan çağır, hatada `fail(...)` kullan, motor durumuna dokunurken `mutex_` al.
- `mutex_` altında asla callback çalıştırma, onun altında bütün nesneleri gezme ve bellekteki bir nesneyi değiştirme.
