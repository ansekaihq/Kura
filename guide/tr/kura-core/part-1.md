# kura-core — bölüm 1: derleme dosyası, genel header, sağlama toplamları, kodlama ve motor

## Bu bölüm nedir

Kura, Ansekai projesinin nesne deposudur (object store). Ansekai, oyun backend platformudur. Kura dosyaları ("nesneler", objects) tek bir diskte tutar. Nesneler "bucket"lar içinde yaşar; bunlar en üst düzeydeki klasörler gibidir (S3 fikri). Kura bir C++23 statik kütüphanesidir. Disk işlerini bir Tsunagi `Loop` üzerinde çalıştırır. Tsunagi, Ansekai'nin üzerine kurulduğu io_uring tabanlı ağ ve dosya motorudur. Bir `Loop`, callback'leri ve io_uring işlemlerini çalıştıran tek bir thread'dir. Kura hiçbir zaman bir loop'u bloklamaz: her disk çağrısı bir callback alır.

Bu bölümde yedi dosya var. `CMakeLists.txt` kütüphaneyi derler. `include/kura/kura.hpp` ve `include/kura/store.hpp`, diğer projelerin kullandığı genel API'dir (Ansekai'nin `storage.cpp`, `routes.cpp` ve `core/disk.hpp` dosyaları bunu include eder). `src/checksum.*` içinde CRC-32C ve SHA-256 vardır. `src/encoding.hpp` sayıları ve metni sabit bir düzende bayt olarak yazar. `src/engine.cpp` (başlık dosyası `src/engine.hpp` ile birlikte) işin kalbidir: bellekteki indeks, write-ahead log, snapshot, fsync gruplama (batching), segment ayırma, compaction (sıkıştırma) ve upload kayıtları burada. Yazıcı ve okuyucu sınıfları (`WriterCore::write`, `finish`, `flush`, `ReaderCore::read`) `src/io.cpp` içindedir. `Engine::open` `src/open.cpp` içindedir. `Store` ve `describe` `src/store.cpp` içindedir. Bunlar bu modülün 2. bölümündedir. Bu rehber, motor onları çağırdığı yerlerde yine de adlarını verir.

Depolama modeli tek paragrafta. Nesne baytları "chunk"lara bölünür. Her chunk, "segment" denen büyük, yalnızca sona ekleme yapılan (append-only) bir dosyaya yazılır (`data/00000001.seg`). Bir chunk'ın 12 baytlık bir başlığı (magic, uzunluk, CRC) ve ardından baytları vardır. Nesnelere dair bilgiler (adlar, boyutlar, chunk'ların yeri) bellekte map'lerde durur. Her değişiklik ayrıca bir "kayıt" (record) olarak bir "log" dosyasına eklenir (`log/0000000000000001.log`). Bir çökmeden sonra belleği yeniden kurmak için log baştan oynatılır (replay). Log büyüdüğünde, belleğin tamamını bir seferde tutan bir "snapshot" dosyası yazılır ve eski loglar silinir. "Sequence" (sıra numarası), her değişiklikte bir artan bir sayaçtır. Replikalar (depoyu kopyalayan diğer düğümler) geçmişi izlemek için `changes(after)` çağırır.

## Baştan sona nasıl çalışır

Küçük bir nesnenin normal put işlemi:

```
caller thread (a Tsunagi loop)
  Store::put -> Engine::put           makes a WriterCore (no disk yet)
  ObjectWriter::write(bytes)          (io.cpp) fills a chunk in memory, hashes with Sha256
  ObjectWriter::finish                (io.cpp) flush():
       Engine::allocate               room in the current segment (or open_segment)
       write chunk to segment file    Engine::mark_written -> generation number
       Engine::commit_put             builds the payload with encode_object
            Engine::commit            lock: check -> ++sequence -> apply -> frame record
            Engine::write_log         write record to the log file at its place
            Engine::logged            ok / retry later / broken
            Engine::request_log_sync  wait for one shared fsync of the log
            sync thread: run_log_sync -> sync_all -> finish_sync -> waiters answered
       callback(ObjectInfo)
       Engine::maybe_snapshot         if the log grew enough
```

Büyük nesneler (birden fazla chunk'lı ya da `kInlineLimit`'ten büyük olanlar) önce chunk'larını segment'e yazar, `sync_data`'yı (segment dosyalarının fsync'i) bekler ve ancak ondan sonra kaydı commit eder. Tek chunk'lık küçük bir nesne (en fazla `kInlineLimit` ve multipart parçası olmayan) ayrıca chunk'ını log kaydının içine de koyar (`PutInline`); böylece log için tek bir fsync yeterli olur.

Güvenliği sağlayan kural: kayıt diske yazılana kadar hiçbir şey görünür olmaz ve hiçbir callback tetiklenmez. Bellek, sıra numarası alınırken aynı anda engine mutex'i altında değiştirilir; böylece log sırası bellek sırasına eşit olur.

Başlatma (`open.cpp` içinde, 2. bölüm): `snapshot` dosyasını `decode_snapshot` ile oku, sonra her log dosyasını sırayla `replay` et; bu da her kayıt için `apply` çağırır. `apply`, hem canlı commit'ler hem de replay için belleği değiştiren tek fonksiyondur.

Compaction:

```
Engine::compact -> choose()      pick segments with little live data
  CompactTask::copy(i)           read each live chunk, allocate room, write copy
  CompactTask::point()           sync_data, then one Relocate record (via commit)
  CompactTask::drop()            erase segments that nothing uses
  CompactTask::remove(...)       unlink files, then fsync the data folder
```

## Dosyalar

### `CMakeLists.txt` — `kura` statik kütüphanesini derler

CMake 3.25 gerekir. Araçlar derleme komutlarını okuyabilsin diye `CMAKE_EXPORT_COMPILE_COMMANDS` ayarlanır.

#### `TSUNAGI_DIR` (cache değişkeni)
Tsunagi kaynağının yolu. Varsayılan, Kura klasörünün yanındaki `../Tsunagi`'dir. Bir üst proje `tsunagi` hedefini zaten tanımladıysa Kura onu tekrar eklemez (`if(NOT TARGET tsunagi)`).

#### `KURA_SANITIZE` (seçenek, varsayılan OFF)
ON olduğunda `TSUNAGI_SANITIZE`'ı zorlar ve derleme ile bağlama seçeneklerine `-fsanitize=address,undefined -fno-omit-frame-pointer` ekler. Bellek hatalarını avlayan testlerde kullanılır.

#### `kura` kütüphane hedefi
Kaynaklar `CONFIGURE_DEPENDS` ile `file(GLOB_RECURSE ... src/*.cpp)` kullanılarak bulunur; böylece `src/` içine eklenen yeni bir `.cpp`, bu dosyayı düzenlemeden bir sonraki derlemede alınır. STATIC bir kütüphanedir. `cxx_std_23` ister (public, yani kullanıcılar da C++23 alır). Public include klasörü `include`'dur. `tsunagi`'yi public, `OpenSSL::Crypto`'yu private olarak bağlar (SHA-256 OpenSSL'den gelir). `-Wall -Wextra` derleme bayrakları private'tır.

#### Yalnızca en üst düzey (top-level) blok
`if(PROJECT_IS_TOP_LEVEL)` testleri etkinleştirir (`add_subdirectory(tests)`) ve `benchmarks/store_bench.cpp` dosyasından `store_bench`'i derler. Benchmark gerçek bir diski ölçer ve onu kendiliğinden çalıştıran bir şey yoktur. Kura bir alt proje olduğunda (Ansekai içinde olduğu gibi) bunların hiçbiri derlenmez.

### `include/kura/kura.hpp` — şemsiye (umbrella) header

Yalnızca `#include "kura/store.hpp"` içerir. Kullanıcılar ikisinden birini include edebilir.

### `include/kura/store.hpp` — genel API

Tüm türler `namespace kura` içindedir. İç yapılar (`detail::Engine`, `detail::WriterCore`, `detail::ReaderCore`) yalnızca forward declare edilir, böylece bu header hafif kalır. `tsunagi::Loop` da forward declare edilmiştir.

#### `enum class Error`
Hata değerleri. Anlamları:
- `NotFound`: nesne anahtarı (key) bucket içinde yok.
- `BucketNotFound`: bucket mevcut değil.
- `BucketExists`: zaten var olan bir bucket oluşturuluyor.
- `BucketNotEmpty`: hâlâ nesneleri olan bir bucket siliniyor.
- `InvalidName`: geçersiz bucket adı, geçersiz key veya fazla büyük metadata.
- `InvalidRange`: nesnenin dışında kalan bir okuma aralığı.
- `TooLarge`: nesne `max_object_size`'dan büyük (writer içinde ortaya çıkar, 2. bölüm).
- `UploadNotFound`: bilinmeyen multipart upload id'si.
- `InvalidPart`: parça numarası 0, eksik parça, tekrarlanan parça veya boş parça listesi.
- `TooOld`: `changes()` zaten atılmış bir geçmiş için çağrıldı. Replika her şeyi baştan kopyalamak zorundadır.
- `Corrupt`: diskteki baytlar sağlama toplamlarıyla uyuşmuyor (veya bir segment eksik).
- `Io`: bir disk işlemi başarısız oldu ya da depo bozuldu (broken).
- `Finished`: writer zaten tüketildi.
- `Busy`: bu writer/reader'ın son çağrısı veya bir compaction/snapshot hâlâ çalışıyor.

#### `Callback<Value>` ve `DoneCallback`
`Callback<Value>`, `std::function<void(std::expected<Value, Error>)>`'dir. Her async çağrı bir değerle ya da bir `Error` ile yanıt verir. `DoneCallback` aynısıdır ama değer taşımaz. Callback'ler, çağrıya verilen loop üzerinde çalışır.

#### `describe(Error)`
Burada bildirilir, `store.cpp` içinde tanımlanır. Loglar için kısa bir ad verir.

#### `struct Options`
`Store::open` için ayarlar:
- `path`: yalnızca bu deponun kullandığı klasör.
- `chunk_size` (varsayılan 1 MiB): her açık writer için tutulan bellek ve tek bir chunk'ın boyutu.
- `segment_size` (varsayılan 1 GiB): mevcut segment bir sonraki chunk'ı alamazsa yeni bir segment açılır.
- `max_object_size` (varsayılan 64 GiB).
- `snapshot_after` (varsayılan 64 MiB): bir snapshot'ın logun yerini almasından önceki log bayt sayısı.
- `kept_changes` (varsayılan 100000): replikalar için kaç değişikliğin tutulacağı.
- `sync` (varsayılan true): yalnızca testler bunu kapatır. Kapalıyken bir çökme, onaylanmış yazmaları kaybedebilir.

#### `struct PutOptions`
`content_type` (varsayılan `application/octet-stream`) ve string çiftlerinden oluşan bir `metadata` map'i. Tür ile tüm adların ve değerlerin toplam boyutu en fazla 2048 bayt olabilir (`valid_options` ile denetlenir).

#### `struct ObjectInfo`
Bir nesne hakkında bilinenler: `bucket`, `key`, `size`, `etag` (baytların SHA-256 hex'i; multipart nesne için, parça hash'lerinin hash'inin hex'i, bir tire ve parça sayısıdır), `content_type`, `metadata`, `created_ms` (unix milisaniye), `sequence` (nesneyi yazan değişiklik, yalnızca artar).

#### `struct Range`
Kısmi okumalar için `offset` ve `length`.

#### `struct ListPage`
`objects` ve `next`. `next` bir değer taşıyorsa, sonraki sayfayı almak için onu `after` olarak ver.

#### `enum class ChangeKind`
`CreateBucket`, `DropBucket`, `Put`, `Delete`.

#### `struct Change`
Geçmişin tek bir adımı: `sequence`, `kind`, `bucket`, `key`. Bucket değişikliklerinde key boştur. Replika bunları sırayla oynatır ve bir put'un baytlarını almak için `get()` kullanır.

#### `struct CompactResult`
Kaldırılan `segments` ve `freed_bytes`.

#### `struct Stats`
`buckets`, `objects`, `bytes` (nesnelerin tuttuğu), `disk_bytes` (segment'lerin kapladığı, compaction bunu `bytes`'a yaklaştırır), `segments`, `uploads`, `sequence`. Bir yönetim paneli için.

#### `class ObjectWriter`
Bir nesnenin baytlarını parça parça alır. `finish()` çağrılana kadar hiçbir şey görünür olmaz. Oluşturulduğu loop'a aittir, callback'ler o loop üzerinde çalışır ve aynı anda yalnızca bir çağrı çalışabilir (aksi halde `Error::Busy`). Bırakılırsa (drop) durur, callback gelmez ve baytları, compaction'ın geri aldığı çöpe dönüşür.
- Move constructor, move assignment ve destructor: `io.cpp` içinde tanımlanır.
- `write(bytes, callback)`: bayt ekler. Callback'e kadar canlı kalmaları gerekir.
- `finish(callback)`: nesneyi görünür yapar. Callback, nesne diske yazıldığında gelir ve `ObjectInfo` verir.
- Private constructor bir `shared_ptr<WriterCore>` alır. Yalnızca `detail::Engine` (friend) bir tane üretebilir.

#### `class ObjectReader`
Baytları parça parça verir. Nesne bu arada silinse bile çalışmaya devam eder (segment'lere shared pointer tutar).
- Move işlemleri ve destructor (`io.cpp` içinde).
- `info()`: `get` çağrıldığı anda alınan `ObjectInfo`.
- `remaining()`: gelmesi kalan bayt sayısı.
- `read(buffer, callback)`: buffer'ı doldurur. Callback bayt sayısını verir, sıfır sonu belirtir. Buffer, callback'e kadar canlı kalmalıdır.

#### `class Store`
Nesne deposu. Her fonksiyon, herhangi bir thread'den o thread'in loop'u ile çağrılabilir. Callback'ler o loop üzerinde çalışır. Yalnızca bir `shared_ptr<detail::Engine>` tutar; copy constructor ve assignment silinmiştir (deleted).
- `static open(loop, options, callback)`: klasörü açar. Callback bir `std::shared_ptr<Store>` alır. Constructor private'tır; destructor ve silinmiş copy bildirilmiştir. Hatalı seçenekler (boş `path`, `chunk_size` 0 veya `chunk_size` artı 12'den küçük `segment_size`) `Error::InvalidName` verir (`Engine::open` içinde denetlenir). Çöken bir depo, son tamamlanmış yazmaya geri döner.
- `create_bucket(loop, name, callback)`: adlar 3 ila 63 küçük harf, rakam, nokta ve tire kullanır.
- `drop_bucket(loop, name, callback)`: yalnızca bucket'ta nesne yoksa.
- `buckets()`: adlar, senkron.
- `put(loop, bucket, key, options)`: bir `ObjectWriter` ya da hata döndürür. Key'ler 1 ila 1024 bayttır.
- `put_bytes(loop, bucket, key, bytes, options, callback)`: zaten bellekte olan bir nesneyi yazar.
- `get(loop, bucket, key, range)`: bir `ObjectReader` döndürür. `range` isteğe bağlıdır (varsayılan yok = tüm nesne). Bu metot `const`'tır.
- `head(bucket, key)`: `ObjectInfo`, senkron.
- `remove(loop, bucket, key, callback)`: bir nesneyi siler.
- `list(bucket, prefix, after, limit)`: key'i `prefix` ile başlayan nesneler, key sırasına göre, varsayılan limit 1000.
- `begin_upload(loop, bucket, key, options, callback)`: multipart upload başlatır, bir upload id'si verir.
- `put_part(loop, upload, number)`: tek bir parça için bir `ObjectWriter` (bir parça asla log içinde inline saklanmaz). Aynı numarayı tekrar yazmak eski parçanın yerini alır.
- `complete_upload(loop, upload, parts, callback)`: parçaları verilen sırayla birleştirir, hiçbir bayt kopyalanmaz.
- `abort_upload(loop, upload, callback)`: upload'u ve parçalarını unutur.
- `changes(after, limit)`: bir sıra numarasından sonraki değişiklikler, replikalar için. Varsayılan `limit` 1000'dir.
- `compact(loop, live_below, callback)`: çoğunlukla çöp olan segment'leri yeniden yazar. `live_below` bir orandır, örneğin 0.5.
- `snapshot(loop, callback)`: logun yerine bir snapshot koyar.
- `stats()`: bir panel için sayılar.

### `src/checksum.hpp` — sağlama toplamı bildirimleri

Namespace `kura::detail`. OpenSSL türü `evp_md_ctx_st`'yi forward declare eder, böylece OpenSSL header'ları bu header'ın dışında kalır.

#### `crc32c(bytes, crc = 0)`
CRC-32C (Castagnoli). Her chunk, her log kaydı ve snapshot bir tane taşır; böylece okurken bozulmuş bir bit bulunur. Daha fazla bayt üzerinde devam etmek için önceki sonucu `crc` olarak ver.

#### `class Sha256`
Parça parça SHA-256. Bir nesnenin içeriğini adlandırır (etag). Taşınabilir (move), kopyalanamaz (copy bildirilmemiştir, kullanıcı tarafından bildirilen move nedeniyle örtük olarak silinir).
- `update(bytes)`, `finish()` 32 bayt döndürür. `finish()`'ten sonra kullanma.

#### `to_hex(bytes, size)`
Küçük harfli hex metin.

### `src/checksum.cpp` — gerçeklemeler

OpenSSL `evp.h` include edilir; `nmmintrin.h` yalnızca x86-64'te include edilir.

#### `kCastagnoli` (sabit)
`0x82f63b78`, ters çevrilmiş (reflected) CRC-32C polinomu.

#### `make_tables()` (private, constexpr)
Derleme zamanında 256 girdili 8 arama tablosu kurar. Tablo 0 klasik bayt tablosudur. Tablo 1 ila 7, bir döngü adımında 8 bayt birden işlenebilsin diye türetilir ("slicing by 8").

#### `kTables`
`make_tables()` sonucudur, derleme zamanında hesaplanır.

#### `crc32c_tables(bytes, crc)` (private)
Taşınabilir yazılım sürümü. crc'yi tersler, her seferinde 8 bayt yer (`memcpy` ile, yani hizalama (alignment) sorunu yok), sonra kuyruğu bayt bayt işler ve tekrar tersler. CPU'da SSE4.2 yoksa ya da x86-64 üzerinde değilse kullanılır.

#### `crc32c_hardware(bytes, crc)` (private, x86-64)
`target("sse4.2")` ile işaretlidir. 8 bayt için `_mm_crc32_u64`, kuyruk için `_mm_crc32_u8` kullanır. Tablolardan birkaç kat hızlıdır. Tablo sürümüyle aynı sonucu verir.

#### `kura::detail::crc32c`
Genel fonksiyon. x86-64'te `__builtin_cpu_supports("sse4.2")` değerini bir kez denetler (fonksiyon-yerel static) ve donanım ya da tablo sürümünü seçer. Çağıranlar: `engine.cpp` (`frame`, `encode_snapshot`, `decode_snapshot`, `replay`, `CompactTask::copy`) ve `io.cpp` (chunk yazma ve okuma).

#### `Sha256::Sha256()`
Bir OpenSSL `EVP_MD_CTX` oluşturur ve SHA-256'yı başlatır. Başarısız olursa `std::bad_alloc` fırlatır.

#### `Sha256::~Sha256()`
`EVP_MD_CTX_free`. nullptr'ı serbest bırakmak (bir move'dan sonra) sorun değildir.

#### Move constructor
Context'i alır ve diğerini nullptr ile bırakır (`std::exchange`).

#### Move assignment
Context'leri takas eder. Eski olan, taşınmış nesne öldüğünde serbest bırakılır.

#### `Sha256::update`
`EVP_DigestUpdate`. Dönüş değeri yok sayılır (belirsiz: hatalar bildirilmez).

#### `Sha256::finish`
32 baytlık bir diziye `EVP_DigestFinal_ex` yapar ve onu döndürür. Dönüş değeri yok sayılır.

#### `to_hex`
`size * 2` yer ayırır, sonra bayt başına iki küçük harfli hex rakamı yazar. `random_id` (upload id'leri), etag'ler ve parça etag'leri için kullanılır.

### `src/encoding.hpp` — sabit düzende baytlar

Tüm sayılar little endian'dır, böylece aynı dosya her makinede açılır. Yalnızca header.

#### `class Encoder`
Dahili bir `std::string`'e ekler.
- `u8`, `u32`, `u64`: sayıyı ekler, düşük bayt önce.
- `text(value)`: bir `u32` uzunluk, sonra baytlar. Sonlandırıcı yok.
- `bytes()`: string'e referans. Çağıranlar ona ham bayt ekler ya da onu `std::move` ile dışarı alır (bu, `engine.cpp` içinde çok yapılır).

Örnek: `text("ab")` şu baytları verir: `02 00 00 00 61 62`.

#### `class Decoder`
Encoder'ın yazdığını bir `string_view`'dan okur (view, Decoder'dan uzun yaşamalıdır). Sonun ötesini asla okumaz. Kısa ya da bozuk bir buffer'da `ok()`'u false yapar ve sonraki her okuma sıfır ya da boş string döndürür.
- `u8`, `u32`, `u64`: bir sayı okur.
- `text()`: bir uzunluk okur, o kadar baytın kaldığını denetler ve bir kopya döndürür. Çok büyük bir uzunluk, bellek ayırmak yerine `ok()`'u false yapar.
- `ok()`: herhangi bir hatadan sonra false.
- `done()`: tüm baytlar tüketildiğinde true (`decode_snapshot` tarafından katı davranmak için kullanılır).
- `take(size, fallback)` (private): sayı fonksiyonlarının ortak okuyucusu.

### `src/engine.hpp` — motor türleri (`engine.cpp` ile birlikte oku)

Bu dosya, bu parçanın dosya listesinde adıyla yoktur ama `engine.cpp`'nin sözleşmesidir; bu yüzden parçaları burada anlatılır. Hepsi `kura::detail` içindedir.

#### `failing_syncs` (inline atomic int)
Testler bunu, o kadar sayıda dosya fsync'inin başarısız bildirmesi için ayarlar; sayfalarını kaybetmiş bir disk gibi. Deponun kendisi bunu asla ayarlamaz. `sync_all` içinde okunur.

#### `kChunkHeader` (12), `kInlineLimit` (64 KiB), `kInlineWeight` (16)
Sabitler tablosuna bak.

#### `Location`
Bir chunk'ın yeri: `segment` id'si, `offset` (başlığın ötesini gösterir), `length`, `crc`. `operator==` vardır.

#### `Object`, `Part`, `Upload`
`Object`, `ObjectInfo` artı chunk listesidir. `Part`, `size`, 32 baytlık bir SHA-256 `hash` ve chunk'lardır. `Upload`, bucket, key, seçenekler ve numaradan `Part`'a bir map'tir.

#### `Segment`
Bir segment dosyası: `id`, `path`, `file`, `size` (verilen bayt), `live` (nesnelerin ve parçaların hâlâ kullandığı bayt), `upload_refs` (parça chunk'ları; compaction böyle bir segment'e dokunmaz), `leases` (buraya yazan ve bitirmeyen writer'lar). Sayıları engine mutex'i korur.

#### `Lease`
Bir writer'ın tuttuğu koruyucu (guard). O var olduğu sürece segment'i compact edilemez. Destructor'ı `Engine::release` çağırır.

#### `LogFile`
Bir log dosyası: `first` (numarası), `path`, `file`, `size`, `last_sequence`. Son sıra numarasını kapsayan bir snapshot onu çöp yapar.

#### `LogWrite`
Log'a giden bir kayıt: dosya sarmalayıcısı (wrapper), kayıt baytları, log, `file_offset`, `start`/`end` (sanal konumlar), loop, callback, `tries`, yeniden deneme `timer`'ı.

#### `Allocation`
`allocate` sonucu: segment, başlığın `offset`'i ve bir `Lease`.

#### `SyncWaiter` ve `SyncState`
`SyncWaiter`; bir loop, ihtiyaç duyduğu konum veya generation ve bir callback'tir. `SyncState`; `durable` (buraya kadar her şey diskte), `running` ve bekleyenleri (waiters) tutar. İki durum vardır: `log_sync_` ve `data_sync_`.

#### `enum class RecordType`
`CreateBucket=1`, `DropBucket=2`, `Put=3`, `Delete=4`, `BeginUpload=5`, `PutPart=6`, `AbortUpload=7`, `CompleteUpload=8`, `Relocate=9`, `PutInline=10`. Bu sayılar diskte durur. Asla yeniden numaralandırma.

#### `Repair`
Bir replay'in bir logda bulduğu chunk: segment, başlık offset'i ve başlık+payload baytları. Open adımı bunları önce geri yazar, çünkü segment onları bir elektrik kesintisinde kaybetmiş olabilir.

#### `Relocation`
Header'da bildirilmiş ve `engine.cpp` içindeki bir `using` satırında adı geçer, ama hiçbir yerde kullanılmaz. Aynı işi `CompactTask::Move` yapar.

#### `WriterCore` ve `ReaderCore`
`ObjectWriter` ve `ObjectReader`'ın arkasındaki ortak durum. Metotları (`write`, `finish`, `flush`, `read`) `io.cpp` içinde tanımlanır (2. bölüm). Alanlar: `dropped`, `busy`, `finished`, bekleyen `chunk`, `inline_chunk`, toplanan `chunks` ve `leases`, çalışan bir `Sha256`, `size` ve writer için `generation`. Reader için: `info`, `chunks`, `starts`, `segments`, `position`, `end` ve tek chunk'lık bir `cache`.

#### `Engine` sınıfı
`enable_shared_from_this`'ten türer. Genel API `Store`'u yansıtır, ayrıca writer'lar için yardımcılar vardır (`allocate`, `mark_written`, `sync_data`, `commit_put`, `commit_part`, `release`). Private: `commit`, `write_log`, `logged`, `apply`, `count_chunks`, `put_object`, `remember`, `request_log_sync`, `run_data_sync`, `run_log_sync`, `finish_sync`, `open_segment`, `open_log`, `encode_snapshot`, `decode_snapshot`, `replay`, `maybe_snapshot`, `choose`. Friend'ler: `OpenTask` (`open.cpp` içinde) ve `CompactTask`.

### `src/engine.cpp` — motor

#### Üstteki sabitler
`kSnapshotMagic`, `kSnapshotVersion`, `kRecordHeader`, `kRecordPrefix`, `kMaxKeySize`, `kMaxMetadataSize`, `kLogTries`, `kLogRetryEvery`, `kChunkMagic`. Tabloya bak. `kChunkMagic`'in `io.cpp` içinde de tanımlı olduğuna dikkat. İkisi eşit kalmalıdır.

#### Anonim namespace yardımcıları

##### `fail(error)`
`std::unexpected(error)` döndürür. Hata dönüşlerini yazmanın kısa yolu.

##### `now_ms()`
`system_clock`'tan milisaniye cinsinden unix zamanı. Multipart nesnelerin `created_ms` değeri için kullanılır.

##### `hex_name(number, digits, suffix)`
Bir sayıyı, sıfırla doldurulmuş küçük harfli hex ve bir sonek olarak `snprintf` ile biçimlendirir. Segment dosyaları 8 hane ve `.seg` kullanır. Log dosyaları 16 hane ve `.log` kullanır. Örnek: 26 numaralı segment `0000001a.seg` olur.

##### `valid_bucket(name)`
3 ila 63 karakter, yalnızca `a-z`, `0-9`, `.` ve `-`; ayrıca `.` ya da `-` ile başlayıp bitmemelidir. `create_bucket` tarafından çağrılır.

##### `valid_key(key)`
Boş değil, en fazla 1024 bayt, NUL baytı yok.

##### `valid_options(options)`
İçerik türü boyutu ile tüm metadata adları ve değerleri toplamı en fazla 2048 olmalıdır.

##### `encode_options(out, options)` / `decode_options(in)`
İçerik türünü, bir sayıyı ve ad/değer çiftlerini yazar ya da okur. Buffer biterse decoder erken durur.

##### `encode_chunks(out, chunks)` / `decode_chunks(in)`
Bir `u32` sayı, sonra chunk başına: segment `u32`, offset `u64`, uzunluk `u32`, crc `u32`.

##### `encode_object(out, object)` / `decode_object(in)`
Bucket, key, size, etag, seçenekler (tür ve metadata), `created_ms`, chunk'lar. Sıra numarası dahil değildir, kaydı o taşır (snapshot onu her nesneden sonra elle ekler).

##### `encode_part(out, part)` / `decode_part(in)`
Size, metin olarak 32 baytlık hash, chunk'lar. Saklanan hash 32 bayt değilse hash sıfır kalır.

##### `frame(type, sequence, payload)`
Bir log kaydı kurar: gövdenin `u32` uzunluğu, gövdenin `u32` CRC-32C'si, sonra gövde = tür baytı + `u64` sıra numarası + payload. Yırtılmış (yarım yazılmış) bir kayıt CRC'de başarısız olur ve replay orada durur.

##### `random_id()`
`std::random_device`'tan 16 rastgele bayt, 32 hex karakter olarak. Upload id'si olarak kullanılır.

##### `sync_all(loop, fds, done)`
Bir loop üzerinde bir dosya tanımlayıcı (file descriptor) listesini (`std::vector<int>`) fsync eder ve hepsi bitince `done(true/false)`'u bir kez çağırır. Geçici `File` sarmalayıcılarına sahip olan ortak bir `Round` oluşturur (fd'ye sahip değiller: `false` argümanı), böylece callback'leri çalışana kadar yaşarlar. Ayrıca testler hata enjekte edebilsin diye `failing_syncs`'i okur. Boş bir liste hemen `done(true)` çağırır.

##### `sync_folder(loop, folder, done)`
Klasörün zaten açık bir `File`'ını alır (yol değil), fd'sini sahip olmayan bir `File` içine sarar ve `sync(callback, false)` çağırır. `false`, Tsunagi'nin `File::sync` fonksiyonunun `data_only` bayrağıdır (varsayılan `true`); yani yalnızca veriyi değil, tam bir sync ister. `done(true/false)` çağırır. Yeni ya da kaldırılmış bir dosya adının çökmeden sağ çıkması için gereklidir. Çağıranlar: `open_segment` (data klasörü), `open_log` (log klasörü), `snapshot` (kök klasör), `CompactTask::remove` (data klasörü).

#### `kura::detail::run_on(target, current, function)`
Hedef mevcut loop ise hemen çağırır. Aksi halde `target->post(function)` yapar. Callback'leri çağıranın verdiği loop üzerinde teslim etmek için kullanılır.

#### `Lease::~Lease()`
`engine->release(*segment)` çağırır.

#### `Engine::Engine(options)`
Seçenekleri saklar ve sync thread'ini başlatır. Thread kendi `Loop`'unu (64 girdi) ve saatlik bir no-op `Timer` oluşturur, çünkü post edilmiş bir iş `run()`'ı ayakta tutmaz ama bir timer tutar. Constructor, thread loop işaretçisini `sync_loop_` içine yayımlayana kadar bir condition variable üzerinde bekler. Notify, yerel değişkenler erken yok olmasın diye kilit altında yapılır. Ayrı bir loop olmasının nedeni: bir çağıranın loop'u işi bittiğinde durabilir ve o zaman diğer loop'ların bekleyenleri asla yanıtlanmazdı.

#### `Engine::~Engine()`
Sync loop'una bir `stop()` post eder. Destructor sync thread'inin kendisinde çalışıyorsa (son sahip bir sync turunun callback'iyse) thread'i ayırır (detach), çünkü bir thread kendi kendine join yapamaz. Aksi halde join yapar.

#### `Engine::options()`
Seçenekleri döndürür.

#### `Engine::release(segment)`
Kilitler ve `segment.leases`'i azaltır. `Lease`'in destructor'ından çağrılır.

#### `Engine::count_chunks(chunks, sign, upload)`
Her chunk'ın segment'inin `live` bayt sayısını `sign * (length + kChunkHeader)` kadar ayarlar. `upload` true ise `upload_refs`'i de değiştirir. Eklerken (`sign > 0`) ayrıca `next_segment_`'i görülen her segment numarasının üzerine çıkarır; böylece log'un andığı bir numara, compaction dosyayı kaldırmış olsa bile yeni bir segment için asla yeniden kullanılmaz. Segment'i bilinmeyen bir chunk atlanır. Çağıranlar: `apply`, `put_object`, `decode_snapshot`.

#### `Engine::remember(kind, sequence, bucket, key)`
`changes_` deque'sine ekler. `kept_changes` girdiden fazlası olursa en eskiler atılır ve `changes_floor_`, atılanın sıra numarası olur. `changes()`, `TooOld` demek için floor'u kullanır.

#### `Engine::apply(type, sequence, payload)`
Bir kayıt yüzünden belleği değiştiren tek yer. Canlı commit'ler için (kilit altında) ve log replay'i için çalışır. Kayıt türüne göre:
- `CreateBucket`: boş bucket'ı oluşturur ve hatırlar.
- `DropBucket`: onu siler ve hatırlar.
- `Put`: nesneyi decode eder ve `put_object` çağırır.
- `PutInline`: aynısı, ama kayıt chunk baytlarını da tutar. Replay sırasında, nesnenin bir chunk'ı varsa ve saklanan baytların boyutu doğruysa, baytlar `repairs_` içine gider; böylece open onları segment'e geri yazabilir.
- `Delete`: bucket ve key varsa chunk'larını çıkarır, siler, hatırlar. Olmayanlar sessizce yok sayılır.
- `BeginUpload`: bir id altında yeni bir `Upload` saklar.
- `PutPart`: upload varsa, o numaralı eski parçayı çıkarır, yenisini ekler (upload referansı olarak sayılır), saklar.
- `AbortUpload`: tüm parçaları çıkarır ve upload'u siler.
- `CompleteUpload`: id'yi, parça numaralarını ve nesneyi okur. Upload ya da bucket yoksa ya da adı geçen herhangi bir parça yoksa yok sayılır (bozuk bir logun replay'i). Aksi halde tüm parça chunk'larını nesnenin chunk'larına ekler (kopyalama yok), parça referanslarını çıkarır, sıra numarasını ayarlar, o key'e ait eski nesne varsa onu çıkarır, yeni chunk'ları ekler, upload'u siler, bir Put hatırlar ve nesneyi saklar.
- `Relocate`: compaction'ın yaptığı taşımaların listesi. Her biri için atlanır eğer: çift iki konum değilse, bucket yoksa, nesne yoksa, sıra numarası kayıtlı sürümden farklıysa, indeks aralık dışındaysa ya da mevcut chunk kayıtlı "from" değilse. Aksi halde eski konumu çıkarır, yenisini ekler ve onu nesnenin içine yerleştirir.
Uç durum: `apply` içindeki bir decoder hatası denetlenmez (belirsiz: CRC'yi geçen bozuk bir payload, boş alanlı bir nesne üretirdi).

#### `Engine::put_object(object, sequence)`
Bir nesneyi bellekte saklar. Bucket yoksa hiçbir şey yapmaz. Sıra numarasını ayarlar, eski sürümün baytlarını geri verir (çıkarır), yeni chunk'ları ekler, bir Put hatırlar ve ekler.

#### `Engine::commit(loop, type, payload, check, after_apply, callback, inline_bytes)`
Ana yazma yolu. Tek bir kilit altında: depo `broken_` ise, `stalled_` ise (bir log yazması yeniden deneniyor) ya da log yoksa `Io` ile reddeder; aksi halde `check()` çalışır (belirli bir hatayla reddedebilir). İzin verilirse: sonraki sıra numarasını alır, `apply` çağırır, `after_apply` çağırır (yeni `ObjectInfo`'yu bellekten okumak için kullanılır), çerçevelenmiş (framed) kaydı kurar, mevcut logda yerini ayırır (`log->size`, `log_position_`), onu `log_writes_` içine kaydeder ve `log_since_snapshot_`'a ekler (inline baytlar `kInlineWeight` kat daha az sayılır). Sonra, kilidin dışında (callback'ler kilit altında asla çalışmaz, çünkü motoru tekrar çağırabilirler), ya reddi yanıtlar ya da bir `LogWrite` işi yapıp `write_log` çağırır. Not: bellek, disk yazmasından önce değiştirilir; bu yüzden sonradan olan bir hata depoyu bozuk (broken) işaretler.

#### `Engine::write_log(job)`
Kaydı, yeni bir `File` sarmalayıcısıyla sabit offset'ine yazar. Callback `logged`'a gider. Motorun yaşamaya devam etmesi için motora bir `shared_ptr` tutar.

#### `Engine::logged(job, written)`
Bir log yazmasının sonucunu ele alır. Başarısız olduysa ve `tries < kLogTries` ise: bir stall sayar (yalnızca ilk denemede), tries'ı artırır, işi `log_retries_` içinde tutar ve işin üzerindeki bir `Timer` ile `kLogRetryEvery` sonra yeniden dener (weak pointer'lar, yani bırakılmış bir motor hiçbir şey yapmaz). Kayıt aynı yere tekrar gider ve sonraki kayıtlar yanıtsız kalır, çünkü bir yeniden başlatma bir deliğin ötesini okuyamaz. Başarılı olduysa ya da denemeler bittiyse: stall'ı temizler, yazmayı `log_writes_` içinden çıkarır, `log_written_`'ı günceller (havada kalan ilk konum ya da son), log dosyasını kirli (dirty) işaretler. Kalıcı olarak başarısız olduysa `broken_ = true`. Sonrasında: bir başarısızlık tüm log sync bekleyenlerini `Io` ile yanıtlar ve callback'i `Io` ile çağırır; bir başarı önce `request_log_sync`, sonra callback'i ve `maybe_snapshot`'ı çağırır.

#### `Engine::request_log_sync(loop, end, callback)`
Log `end`'e kadar kalıcı (durable) olana dek bekler. `options_.sync` false ise hemen yanıtlar. Kilit altında: zaten kalıcıysa yanıtlar; bozuksa `Io` ile yanıtlar (başarısız bir fsync'ten sonra bir sonraki, çekirdeğin attığı sayfalar için "evet" diyebilir; bu yüzden yeni hiçbir söz verilmez); aksi halde bir bekleyen kuyruğa alır ve çalışan bir tur yoksa `run_log_sync`'i sync loop'una post ederek bir tur başlatır. Bu sayede birçok yazma tek bir fsync'i paylaşır.

#### `Engine::run_log_sync(loop)`
Kilit altında, hedef olarak `log_written_`'ı ve kirli log dosyalarının listesini alır; kirli kümeyi temizler. Sonra onlara `sync_all` yapar ve `finish_sync` ile bitirir. Kalıcılık yalnızca havada kalan ilk kayda kadardır.

#### `Engine::sync_data(loop, generation, callback)`
Segment dosyaları için aynı fikir: `generation` numaralı generation diske yazılana kadar bekler. `sync` kapalıysa ya da `generation == 0` ise hemen yanıtlar. Writer'lar (log kaydından önce), `snapshot` ve compaction tarafından kullanılır.

#### `Engine::run_data_sync(loop)`
Hedef olarak `written_generation_`'ı ve tüm kirli segment'lerin fd'lerini alır (yaşasınlar diye shared pointer tutar), kirli kümeyi temizler, `sync_all`, `finish_sync`.

#### `Engine::finish_sync(state, loop, reached, failed)`
Bir sync turu bittiğinde çağrılır. Başarısız olduysa (ya da depo zaten bozuksa): `broken_` ayarlar ve tüm bekleyenleri `Io` ile yanıtlar. Aksi halde `durable`'ı `reached`'e yükseltir, bekleyenleri bitenler ve hâlâ bekleyenler olarak böler (`std::ranges::partition`). Sonra başka bir tura ihtiyaç olup olmadığına karar verir: bekleyenler kaldıysa ve kalıcı olandan fazlası yazıldıysa evet. Bekleyenler kilidin dışında, her biri kendi loop'unda `run_on` ile yanıtlanır. Başka bir tur gerekiyorsa hemen başlar.

#### `Engine::mark_written(segment)`
Writer'lar bir chunk yazdıktan sonra çağırır. Segment'i kirli işaretler ve `sync_data` için yeni `written_generation_`'ı döndürür.

#### `Engine::allocate(loop, bytes, callback)`
Mevcut segment içinde `bytes` için yer verir: offset = mevcut boyut, boyut büyür, `leases++` ve bir `Lease` yerinde kurulur (geçici bir nesne, destructor'ında serbest bırakırdı). Sığmazsa (ya da segment yoksa), istek `room_waiters_` içine park edilir ve `open_segment` başlar (yalnızca bir kez, `opening_segment_` ile korunur); yeni segment var olduğunda bekleyenler `allocate`'i yeniden dener. Açma başarısız olduysa `Io` alırlar. Callback kilidin dışında çalışır.

#### `Engine::open_segment(loop)`
Sonraki segment id'sini alır, `data/<id>.seg` dosyasını `exclusive` ile oluşturur (bir dosyayı asla yeniden kullanmaz), data klasörünü fsync eder (henüz hiçbir şey içine işaret etmeden bir çökme olursa bile ad sağ çıkmalıdır), sonra onu `segments_` içine kaydeder ve `current_` yapar. Sonra tüm bekleyenleri true ya da false ile uyandırır.

#### `Engine::open_log(loop, done)`
`log/` içindeki yeni bir log dosyası için aynısı: sonraki numara, exclusive oluşturma, log klasörünü fsync, sonra `logs_`'a ekler ve onu mevcut `log_` yapar. `snapshot` ve (2. bölüm) open tarafından kullanılır.

#### `Engine::create_bucket`
Adı doğrular (`InvalidName`), sonra `BucketExists` denetimiyle bir `CreateBucket` kaydını `commit` eder.

#### `Engine::drop_bucket`
Şu denetimle bir `DropBucket` kaydını `commit` eder: `BucketNotFound` ya da `BucketNotEmpty`.

#### `Engine::buckets()`
Kilitler ve bucket adlarını listeler.

#### `Engine::put(loop, bucket, key, options)`
Key'i ve seçenekleri (`InvalidName`) ve bucket'ın var olduğunu (`BucketNotFound`) denetler, sonra bir `WriterCore` kurar ve bir `ObjectWriter` döndürür. Henüz disk işi yok. Bucket, commit zamanında tekrar denetlenir.

#### `Engine::put_part(loop, upload, number)`
Numara 0 ise `InvalidPart`, bilinmiyorsa `UploadNotFound`. Upload'un bucket ve key'ini, `upload` ve `number` ayarlanmış bir `WriterCore` içine kopyalar (onu bir parça writer'ı olarak işaretleyen budur).

#### `Engine::commit_put(loop, object, callback, inline_chunk)`
Nesneyi (inline ise chunk baytlarını da) encode eder ve bir `Put` ya da `PutInline` kaydı commit eder. Denetim, bucket'ın hâlâ var olmasıdır. `after_apply`, saklanan `ObjectInfo`'yu (gerçek sıra numarasıyla) bir sonuca kopyalar. Callback o bilgiyi ya da hatayı alır. `WriterCore::finish` tarafından çağrılır.

#### `Engine::commit_part(loop, upload, number, part, callback)`
Bir `PutPart` kaydı commit eder. Denetim, upload'un hâlâ var olmasıdır. Callback, yalnızca `size` ve `etag` (parça hash'inin hex'i) taşıyan bir `ObjectInfo` alır.

#### `Engine::get(loop, bucket, key, range)`
Kilit altında: nesneyi bulur, bilgisini ve chunk listesini kopyalar ve her chunk için segment'i arar (eksik biri `Corrupt` verir), her chunk'ın başlangıç offset'ini kaydeder ve her segment'e bir `shared_ptr` tutar; böylece compaction ya da silme dosyayı elinden çekip alamaz. Sonra aralığı denetler: `offset > size` ya da `length > size - offset` ise `InvalidRange` olur (taşmayı önleyecek şekilde yazılmıştır). `position` ve `end`'i ayarlar. Bir `ObjectReader` döndürür.

#### `Engine::head(bucket, key)`
`BucketNotFound`, `NotFound` ya da bilgi.

#### `Engine::remove(loop, bucket, key, callback)`
Bir `Delete` kaydı commit eder; denetim `BucketNotFound` ya da `NotFound` verir. Chunk'lar yalnızca çöp olur; diski compaction boşaltır.

#### `Engine::list(bucket, prefix, after, limit)`
Nesneler sıralı bir map içindedir. `lower_bound(prefix)`'ten başlar, ya da `after` ayarlıysa `upper_bound(after)`'tan (ve `after`, `prefix`'ten küçükse prefix'ten başlar). Key'ler prefix ile başladığı sürece yürür. Sayfa dolduğunda ve bir nesne daha olduğunda, `next` sayfanın son key'i olur. Örnek: key'ler a1,a2,a3, limit 2: ilk sayfa [a1,a2], next "a2"; after "a2" ile ikinci çağrı [a3] verir ve next yoktur. Limit 0, herhangi bir nesne eşleşirse tanımsız davranıştır (undefined behavior): `page.objects.size() == limit` hemen true olur ve `back()` boş bir vector üzerinde çalışır. Ne `Engine::list` ne de `Store::list` bunu korur.

#### `Engine::begin_upload(loop, bucket, key, options, callback)`
Key'i ve seçenekleri doğrular, rastgele bir id üretir, bir `BeginUpload` kaydı commit eder (denetim: bucket var) ve id ile yanıtlar.

#### `Engine::complete_upload(loop, upload_id, numbers, callback)`
Kilit altındaki ilk geçiş nesneyi commit etmeden kurar: hatalar `UploadNotFound`, `InvalidPart` (boş liste, eksik parça ya da tekrarlanan bir numara). Parça boyutlarını toplar ve her parçanın 32 baytlık hash'ini yeni bir `Sha256`'ya besler. Etag, o hash'in hex'i, bir tire ve parça sayısıdır (S3 gibi). İçerik türünü ve metadata'yı kopyalar ve `created_ms`'i ayarlar. Sonra bir `CompleteUpload` kaydı commit eder. Parçalar denetim ile commit arasında değişebileceğinden, commit kendi kilidi altında tekrar denetler. Chunk listesi burada kurulmaz: `apply` parçaların chunk'larını birleştirir. Bu yüzden etag, tüm baytların hash'i değildir.

#### `Engine::abort_upload(loop, upload, callback)`
`AbortUpload` commit eder; denetim `UploadNotFound` verir.

#### `Engine::changes(after, limit)`
`after < changes_floor_` ise `TooOld`. Aksi halde sıra numarası `after`'dan büyük olan en fazla `limit` değişikliği, sırayla.

#### `Engine::stats()`
Kilit altında: bucket'ları, upload'ları, segment'leri, nesneleri sayar, nesne boyutlarını (`bytes`) ve segment boyutlarını (`disk_bytes`) toplar. Her nesnenin üzerinden geçer, bu yüzden büyük bir depoda zaman alır.

#### `Engine::encode_snapshot()`
Tüm belleği yazar: magic, sürüm, `sequence_`, `changes_floor_`, `next_segment_`, sonra her bucket için adı, nesne sayısı ve her nesne (sıra numarasıyla), sonra parçalarıyla upload'lar ve en sonda bir CRC-32C. Çağıran kilidi tutar.

#### `Engine::decode_snapshot(bytes)`
Çok kısaysa, sondaki CRC uyuşmuyorsa ya da magic/sürüm farklıysa false. `sequence_`'ı, `snapshot_sequence_`'ı, `changes_floor_`'ı (en az `sequence_`, çünkü değişiklik listesi snapshot içinde değildir), `next_segment_`'i ve tüm bucket'ları, nesneleri (chunk'ları sayarak) ve upload'ları geri yükler. Yalnızca decoder `ok()` ve `done()` ise (her bayt tüketilmişse) true döndürür. false döndüğünde motorun bir kısmı yarım dolu olabilir (belirsiz: open'ın bunu nasıl ele aldığı `open.cpp` içindedir).

#### `Engine::replay(bytes, log)`
Bellekteki bir log dosyasında yürür. Her kayıt: en az header+prefix bayt, makul bir uzunluk ve eşleşen bir CRC gerektirir, aksi halde durur (yırtık bir kuyruk). Mevcut `sequence_`'a eşit ya da ondan küçük kayıtlar atlanır (snapshot zaten onlara sahip) ama yine de `log.last_sequence`'ı yükseltir. Diğerleri `apply`'dan geçer ve `sequence_`'ı ayarlar. `apply` onarımları (repairs) toplasın diye döngü boyunca `replaying_` true'dur.

#### `Engine::maybe_snapshot(loop)`
Çalışan bir snapshot yoksa ve `log_since_snapshot_ >= snapshot_after` ise, boş bir callback ile `snapshot` başlatır. Her başarılı log sync'inden sonra çağrılır.

#### `Engine::snapshot(loop, callback)`
Depo bozuksa (bellek diskin kaybettiği değişiklikleri tutuyor olabilir) `Io` ile, başka bir snapshot çalışıyorsa `Busy` ile reddeder. Adımlar: 1) her eski log kapsansın diye yeni bir log açar; 2) kilit altında snapshot'ı encode eder, kapsanan sıra numarasını ve yazılmış generation'ı hatırlar, `log_since_snapshot_`'ı sıfırlar; 3) `sync_data` (küçük nesneler şimdiye kadar yalnızca bir logda güvende olabilir); 4) `snapshot.tmp`'yi yazar, fsync eder; 5) onu `snapshot` olarak yeniden adlandırır (atomik takas); 6) kök klasörü fsync eder; 7) mevcut log olmayan ve `last_sequence <= covered` olan log dosyalarını siler; 8) `snapshotting_` bayrağını temizler ve yanıtlar. Herhangi bir hata `Io` ile yanıtlar ve bayrağı temizler. Eski logların silinmesi at-ve-unut (fire and forget) şeklindedir.

#### `CompactTask` (struct, `kura::detail` içinde)
Tek bir compaction'ın durumu. Loop'u, motoru, callback'i, aday segment'leri, bir `Move` listesini (bucket, key, nesne sıra numarası, chunk indeksi, `from` konumu, kaynak segment, `to` konumu), yeni kopyalar için lease'leri ve son yazılan generation'ı tutar.
- `finish(result)`: `compacting_`'i temizler ve bir kez yanıtlar.
- `copy(index)`: `index` numaralı taşımayı kopyalar. Chunk baytlarını bir başlık boşluğundan sonra okur ve uzunluğu ile CRC'yi denetler. Okunamayan ya da CRC'de başarısız olan bir chunk olduğu yerde bırakılır (`to = from`), böylece bir okuyucu aynı sorunu görür. Aksi halde başlığı kurar (`kChunkMagic`, uzunluk, crc), yer için `allocate` yapar, yazar, `to`'yu kaydeder, lease'i tutar, `mark_written` çağırır, sonra devam eder. Listenin sonunda `point()` çağırır. Bir allocate ya da yazma hatası tüm görevi bitirir.
- `point()`: hiçbir şey onlara işaret etmeden önce kopyalar diskte olsun diye `sync_data`. Gerçekten taşınan taşımaları sayar. Hiç yoksa `drop()`'a gider. Aksi halde tüm taşımaları listeleyen tek bir `Relocate` kaydı commit eder, sonra `drop()`.
- `drop()`: lease'leri bırakır, sonra kilit altında `live == 0`, `leases == 0`, `upload_refs == 0` olan ve mevcut olmayan aday segment'leri siler, `segments` ve `freed_bytes`'ı toplar. Sonra `remove`.
- `remove(removed, index, result)`: dosyaları tek tek unlink eder (hataları yok sayarak), sonra data klasörünü fsync eder ve sonuçla bitirir.

Kaldırılmış bir segment'i zaten tutan bir okuyucu okumaya devam eder, çünkü açık dosyaya bir `shared_ptr` tutar.

#### `Engine::compact(loop, live_below, callback)`
Görevi kurar. Kilit altında: biri çalışıyorsa `Busy`, bozuksa `Io`; aksi halde `choose` yapar ve `compacting_`'i ayarlar. Sonra `copy(0)`.

#### `Engine::choose(task, live_below)`
Çağıran kilidi tutar. Bir segment şu durumda adaydır: mevcut değil, boş değil, lease'i yok, upload referansı yok ve `live < size * live_below`. Sonra bir adayda yaşayan her nesnenin her chunk'ı bir `Move` olur. Maliyet: tüm nesnelerin üzerinden geçer.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| `Options::chunk_size` | 1 MiB | Açık writer başına bellek, bir chunk'ın boyutu |
| `Options::segment_size` | 1 GiB | Tek bir segment dosyasının en büyük boyutu |
| `Options::max_object_size` | 64 GiB | En büyük nesne |
| `Options::snapshot_after` | 64 MiB | Otomatik snapshot'tan önceki ağırlıklı log baytı |
| `Options::kept_changes` | 100000 | Replikalar için tutulan değişiklikler |
| `Options::sync` | true | Yanıtlamadan önce fsync; yalnızca testlerde kapalı |
| `kMaxKeySize` | 1024 | Bayt cinsinden en uzun key |
| `kMaxMetadataSize` | 2048 | İçerik türü artı tüm metadata adları ve değerleri |
| bucket adı | 3 ila 63 karakter | `a-z 0-9 . -`, `.` ya da `-` ile başlamaz ve bitmez |
| `kChunkHeader` | 12 | Her chunk'tan önce Magic (4) + uzunluk (4) + CRC (4) |
| `kChunkMagic` | `0x3148484b` (little endian metin olarak "KHH1") | Bir chunk'ın başlangıç işareti; `io.cpp` içinde de tanımlı |
| `kInlineLimit` | 64 KiB | Bu boyuta kadar tek chunk'lı nesneler log kaydının içinde de taşınır |
| `kInlineWeight` | 16 | Inline baytlar snapshot tetikleyicisine bu kadar kat daha az sayılır |
| `kRecordHeader` | 8 | Bir log kaydının uzunluğu ve CRC'si |
| `kRecordPrefix` | 9 | Tür (1) ve sıra numarası (8), CRC ile kapsanır |
| `kSnapshotMagic` | `0x53484b4b` | Bir snapshot dosyasını işaretler |
| `kSnapshotVersion` | 1 | Snapshot düzeninin sürümü |
| `kLogTries` | 60 | Başarısız bir log yazması için ek denemeler |
| `kLogRetryEvery` | 1 saniye | Bu denemeler arasındaki bekleme |
| `kCastagnoli` | `0x82f63b78` | CRC-32C polinomu (reflected) |
| sync loop girdileri | 64 | Sync thread'inin loop boyutu |
| sync thread timer'ı | 1 saat | Sync loop'unu çalışır tutan no-op timer |
| upload id | 32 hex karakter | 16 rastgele bayttan |
| dosyalar | `data/%08x.seg`, `log/%016x.log`, `snapshot`, `snapshot.tmp` | Depo klasörünün düzeni |

## Dikkat edilecek tuzaklar

- Bir callback'i engine mutex'i altında asla çalıştırma. `commit`, `allocate`, `finish_sync` ve diğerleri ihtiyaçları olanı kopyalar, kilidi açar ve ancak sonra callback'i çağırır. Bu kuralı koru.
- `apply`, canlı commit'ler ve replay tarafından ortak kullanılır. `apply`'daki bir değişiklik eski logların nasıl okunduğunu değiştirir. Kayıt düzenleri ve `RecordType` numaraları diskte durur ve değişmemelidir; bunun yerine sonraki numarayla yeni bir tür ekle.
- Bellek, log yazması bitmeden değiştirilir. Kalıcı bir log yazma hatası `broken_` ayarlar ve o andan itibaren tüm yazmalar, snapshot'lar ve compaction'lar `Io` ile başarısız olur. Yalnızca depoyu yeniden açmak bunu düzeltir.
- Başarısız bir log yazması aynı yerde yeniden denenir ve bu sırada yeni commit'ler reddedilir (`stalled_`). Bu bilerek yapılmıştır, logdaki bir delik, ondan sonraki her şeyi kaybettirirdi.
- Herhangi bir başarısız fsync'ten sonra depo bozuk işaretlenir, çünkü bir sonraki fsync çekirdeğin attığı sayfalar için başarılı olabilir.
- Sync turları motorun kendi thread'inde ve loop'unda çalışır. Bekleyenler kendi loop'larında `run_on` ile yanıtlanır. Motorun son sahibi o thread olabilir, bu yüzden destructor bu durumda detach eder.
- `next_segment_` asla düşmemeli ya da logun hâlâ andığı bir numarayı yeniden kullanmamalıdır. `count_chunks` ve snapshot bunu güvende tutar.
- Compaction, `leases` ya da `upload_refs` olan segment'leri atlar. Parça chunk'ları, upload tamamlanana ya da iptal edilene kadar oldukları yerde kalır.
- `CompleteUpload` bayt kopyalamaz, bu yüzden nesne chunk konumlarını parçalarla paylaşır. Multipart etag, tüm içeriğin SHA-256'sı değildir.
- `kChunkMagic` hem `engine.cpp` hem de `io.cpp` içinde vardır. İkisini birden değiştir ya da hiçbirini.
- `Decoder` buffer'a bakar (view), kopyalamaz. Decode ederken buffer'ı canlı tut.
- `Sha256::update` ve `finish`, OpenSSL hatalarını yok sayar.
- `limit` 0 ile `Engine::list` güvensizdir: herhangi bir nesne eşleştiğinde boş bir vector üzerinde `page.objects.back()`. `Store::list`, `limit`'i olduğu gibi geçirir; bu yüzden çağıranlar asla 0 vermemelidir.
- `stats()` ve `choose()` kilit altında tüm nesnelerin üzerinden geçer. Çok büyük depolarda yavaş olmalarını bekle.
- `file(GLOB_RECURSE ...)` yeni kaynak dosyalar için CMake düzenlemesi gerekmediği anlamına gelir, ama silinen bir dosya için yeniden yapılandırma (reconfigure) gerekir.

## Nasıl değiştirilir

1. Yeni bir log kayıt türü ekle (örneğin bir "nesneyi yeniden adlandır"): `src/engine.hpp` içindeki `RecordType`'a sonraki numarayla (11) bir değer ekle. `engine.cpp` içindeki `Engine::apply`'a bir `case` ekle. Payload'u `Encoder` ile kuran ve bir `check` lambda'sıyla `commit` çağıran genel bir metot yaz (`store.hpp`, `store.cpp`, `engine.hpp` içindeki `Engine`). Replikaların gördüğünü değiştiriyorsa `remember` çağır. Chunk'lara dokunuyorsa `count_chunks`'ı doğru tut. `tests/store_test.cpp` içine bir test ve bir çökme (crash) testi ekle.
2. Yeni bir hata ekle: onu `include/kura/store.hpp` içindeki `enum class Error`'a ve `src/store.cpp` içindeki `describe`'a ekle. `engine.cpp` içinden `fail(...)` ile döndür.
3. Yeni bir seçenek ekle: alanı varsayılanıyla `store.hpp` içindeki `Options`'a ekle, kuralları gerekiyorsa `src/open.cpp` içindeki `Engine::open` doğrulamasında denetle, sonra `engine.cpp` içinde `options_` üzerinden oku.
4. Snapshot düzenini değiştir: `kSnapshotVersion`'ı artır ve `decode_snapshot`'ın eski sürümü okuyabilmesini (ya da reddetmesini) sağla. `encode_snapshot` ve `decode_snapshot`'ı birlikte düzenle. Mevcut depolar yeni bir sürümü decode edemez, bu yüzden nasıl geçiş yapacaklarına karar ver.
5. Compaction seçimini değiştir: `Engine::choose`'u düzenle (segment filtresi ve `live_below` kuralı). `CompactTask` içindeki copy, point ve drop adımlarının değişmesi gerekmez.
