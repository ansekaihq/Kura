# kura-core — bölüm 1: derleme dosyası, genel header, sağlama toplamları, kodlama ve motor

## Bu bölüm nedir

Kura, Ansekai projesinin nesne deposudur (object store). Ansekai, oyun backend platformudur. Kura dosyaları ("nesneler", objects) tek bir diskte tutar. Nesneler "bucket"lar içinde yaşar; bunlar en üst düzeydeki klasörler gibidir (S3 fikri). Kura bir C++23 statik kütüphanesidir. Disk işlerini bir Tsunagi `Loop` üzerinde çalıştırır. Tsunagi, Ansekai'nin üzerine kurulduğu io_uring tabanlı ağ ve dosya motorudur. Bir `Loop`, callback'leri ve io_uring işlemlerini çalıştıran tek bir thread'dir. Kura hiçbir zaman bir loop'u bloklamaz: her disk çağrısı bir callback alır.

Bu bölümde on bir dosya var. `CMakeLists.txt` kütüphaneyi derler. `include/kura/kura.hpp` ve `include/kura/store.hpp`, diğer projelerin kullandığı genel API'dir (Ansekai'nin `storage.cpp`, `routes.cpp` ve `core/disk.hpp` dosyaları bunu include eder). `src/checksum.*` içinde CRC-32C ve SHA-256 vardır. `src/encoding.hpp` sayıları ve metni sabit bir düzende bayt olarak yazar. `src/engine.cpp` (başlık dosyası `src/engine.hpp` ile birlikte) işin kalbidir: bellekteki indeks, write-ahead log, snapshot, fsync gruplama (batching), segment ayırma, compaction (sıkıştırma) ve upload kayıtları burada. Yazıcı ve okuyucu sınıfları (`WriterCore::write`, `finish`, `flush`, `ReaderCore::read`) `src/io.cpp` içindedir. `Engine::open` `src/open.cpp` içindedir. `Store` ve `describe` `src/store.cpp` içindedir. Bunlar bu modülün 2. bölümündedir. Bu rehber, motor onları çağırdığı yerlerde yine de adlarını verir.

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
Engine::compact -> CompactTask::start -> choose()   pick segments with little live data, the emptiest first
  CompactTask::walk()            find the chunks in them, a few objects at a time (next_objects)
  for every segment:             next_candidate (does it fit on the disk) -> next_batch
    CompactTask::copy(i)         read each live chunk, allocate room, write copy
    CompactTask::point()         sync_data, then one Relocate record for the batch (via commit)
    CompactTask::drop()          wait for the log, then unlink the empty segment
  CompactTask::sync_names()      fsync the data folder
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
- `BucketNotEmpty`: içinde hâlâ nesne olan bir bucket'ı silmek.
- `InvalidName`: geçersiz bucket adı, geçersiz key veya fazla büyük metadata.
- `InvalidRange`: nesnenin dışında kalan bir okuma aralığı.
- `TooLarge`: nesne `max_object_size`'dan büyük (yazıcıda verilir, 2. bölüm) ya da bir upload'un parçaları birlikte öyle.
- `UploadNotFound`: bilinmeyen multipart upload id'si.
- `InvalidPart`: parça numarası 0 ya da 10000'den büyük, eksik parça, tekrarlanan parça, boş parça listesi ya da upload tamamlanırken değiştirilen bir parça.
- `TooOld`: `changes()` zaten atılmış bir geçmiş için çağrıldı. Replika her şeyi baştan kopyalamak zorundadır.
- `Corrupt`: diskteki baytlar checksum'larıyla eşleşmiyor, bir nesne chunk'larına uymuyor ya da bir segment eksik; okunmayan kayıt bulan bir açılıştan sonra `compact` da bunu verir.
- `Io`: bir disk işlemi başarısız oldu ya da depo bozuldu (broken).
- `Finished`: writer zaten tüketildi.
- `Busy`: bu yazıcının/okuyucunun son çağrısı ya da bir compaction/snapshot hâlâ sürüyor.
- `NoSpace`: disk neredeyse dolu (bkz. `Options::keep_free`) ya da bir yazma yer bulamadı. Okuma ve silme yine çalışır.
- `TooMany`: `max_buckets` ya da `max_uploads` sınırına gelindi.

#### `Callback<Value>` ve `DoneCallback`
`Callback<Value>`, `std::function<void(std::expected<Value, Error>)>`'dir. Her async çağrı bir değerle ya da bir `Error` ile yanıt verir. `DoneCallback` aynısıdır ama değer taşımaz. Callback'ler, çağrıya verilen loop üzerinde çalışır.

#### `describe(Error)`
Burada bildirilir, `store.cpp` içinde tanımlanır. Loglar için kısa bir ad verir.

#### `struct Options`
`Store::open` için ayarlar:
- `path`: yalnızca bu deponun kullandığı klasör.
- `chunk_size` (varsayılan 1 MiB, en çok 1 GiB): tek bir chunk'ın boyutu ve açık bir yazıcının en fazla belleği.
- `segment_size` (varsayılan 1 GiB): mevcut segment bir sonraki chunk'ı alamazsa yeni bir segment açılır.
- `max_object_size` (varsayılan 64 GiB).
- `snapshot_after` (varsayılan 64 MiB): bir snapshot'ın logun yerini almasından önceki log bayt sayısı.
- `kept_changes` (varsayılan 100000): replikalar için kaç değişikliğin tutulacağı. Adları en çok 32 MiB tutar, uzun key'lerle daha az değişiklik tutulur.
- `sync` (varsayılan true): yalnızca testler bunu kapatır. Kapalıyken bir çökme, onaylanmış yazmaları kaybedebilir.
- `keep_free` (varsayılan 64 MiB): yedek alan. Yeni nesneler diskin bu kadarını, küçük bir diskte yirmide birini boş bırakır. Log, snapshot ve compaction onu kullanabilir, bkz. `Engine::has_room`.
- `max_buckets` (varsayılan 10000), `max_uploads` (varsayılan 10000): fazlası `TooMany` verir.
- `upload_lifetime` (varsayılan 7 gün): bu kadar süre parça almayan bir upload, sonraki compaction'da ya da `max_uploads` sınırına gelindiğinde unutulur. Deponun açılması bir parça gibi sayılır, süre diske yazılmaz.

#### `struct PutOptions`
`content_type` (varsayılan `application/octet-stream`) ve string çiftlerinden oluşan bir `metadata` map'i. Tür ile tüm adların ve değerlerin toplam boyutu en fazla 2048 bayt olabilir (`valid_options` ile denetlenir).

#### `struct ObjectInfo`
Bir nesne hakkında bilinenler: `bucket`, `key`, `size`, `etag` (baytların SHA-256 hex'i; multipart nesne için, parça hash'lerinin hash'inin hex'i, bir tire ve parça sayısıdır), `content_type`, `metadata`, `created_ms` (unix milisaniye), `sequence` (nesneyi yazan değişiklik, yalnızca artar).

#### `struct Range`
Kısmi okumalar için `offset` ve `length`.

#### `struct ListPage`
`objects` ve `next`. `next` bir değer taşıyorsa, sonraki sayfayı almak için onu `after` olarak ver.

#### `struct UploadInfo`
Açık bir upload: `id`, `bucket`, `key`, `parts` (kaç tane) ve `bytes` (tuttukları). `find_upload` ve `uploads` verir.

#### `enum class ChangeKind`
`CreateBucket`, `DropBucket`, `Put`, `Delete`.

#### `struct Change`
Geçmişin tek bir adımı: `sequence`, `kind`, `bucket`, `key`. Bucket değişikliklerinde key boştur. Replika bunları sırayla oynatır ve bir put'un baytlarını almak için `get()` kullanır.

#### `struct CompactResult`
Kaldırılan `segments` ve `freed_bytes`.

#### `struct Stats`
`buckets`, `objects`, `bytes` (nesnelerin tuttuğu), `disk_bytes` (segment'lerin kapladığı, compaction bunu `bytes`'a yaklaştırır), `segments`, `uploads`, `sequence`, `unread_records` (açılışın okuyamadığı kayıtlar: bir logun bozuk bir yerinin arkasındaki sağlam kayıtlar ve iki log arasında eksik olanlar; değişiklikleri depoda yoktur). Bir yönetim paneli için. Elektrik kesintisinden sonra okunmayan kayıtlar, kimseye saklandığı söylenmemiş yazmalardır. Kesinti yoksa disk bir şey kaybetmiştir ve deponun bir kopyası gerekir.

#### `class ObjectWriter`
Bir nesnenin baytlarını parça parça alır. `finish()` çağrılana kadar hiçbir şey görünür olmaz. Oluşturulduğu loop'a aittir, callback'ler o loop üzerinde çalışır ve aynı anda yalnızca bir çağrı çalışabilir (aksi halde `Error::Busy`). Bırakılırsa (drop) durur, callback gelmez ve baytları, compaction'ın geri aldığı çöpe dönüşür.
- Move constructor, move assignment ve destructor: `io.cpp` içinde tanımlanır.
- `write(bytes, callback)`: bayt ekler. Callback'e kadar canlı kalmaları gerekir. Belleğe sığan baytlar hemen alınır: callback o zaman `write` dönmeden önce çalışır.
- `finish(callback)`: nesneyi görünür yapar. Callback, nesne diske yazıldığında gelir ve `ObjectInfo` verir.
- Private constructor bir `shared_ptr<WriterCore>` alır. Yalnızca `detail::Engine` (friend) bir tane üretebilir.

#### `class ObjectReader`
Baytları parça parça verir. Nesne bu arada silinse bile çalışmaya devam eder (segment'lere shared pointer tutar).
- Move işlemleri ve destructor (`io.cpp` içinde).
- `info()`: `get` çağrıldığı anda alınan `ObjectInfo`.
- `remaining()`: gelmesi kalan bayt sayısı.
- `read(buffer, callback)`: buffer'ı doldurur. Callback bayt sayısını verir, sıfır sonu belirtir. Buffer, callback'e kadar canlı kalmalıdır.

#### `class Store`
Nesne deposu. Her fonksiyon, herhangi bir thread'den o thread'in loop'u ile çağrılabilir. Callback'ler o loop üzerinde çalışır, bu yüzden loop onlar gelene kadar yaşamalıdır. Destructor `Engine::close` çağırır: süren bir snapshot durur, callback'i gelmez ve diskte yer bekleyen bir değişiklik başarısız olur. Sınıf yalnızca bir `shared_ptr<detail::Engine>` tutar; copy constructor ve assignment silinmiştir (deleted).
- `static open(loop, options, callback)`: klasörü açar. Callback bir `std::shared_ptr<Store>` alır. Constructor private'tır; destructor ve silinmiş copy bildirilmiştir. Hatalı seçenekler (boş `path`, `chunk_size` 0 veya `chunk_size` artı 12'den küçük `segment_size`) `Error::InvalidName` verir (`Engine::open` içinde denetlenir). Çöken bir depo, son tamamlanmış yazmaya geri döner.
- `create_bucket(loop, name, callback)`: adlar 3 ila 63 küçük harf, rakam, nokta ve tire kullanır.
- `drop_bucket(loop, name, callback)`: yalnızca bucket'ta nesne yoksa. Açık upload'ları da onunla unutulur.
- `buckets()`: adlar, senkron.
- `put(loop, bucket, key, options)`: bir `ObjectWriter` ya da hata döndürür. Key'ler 1 ila 1024 bayttır.
- `put_bytes(loop, bucket, key, bytes, options, callback)`: zaten bellekte olan bir nesneyi yazar.
- `get(loop, bucket, key, range)`: bir `ObjectReader` döndürür. `range` isteğe bağlıdır (varsayılan yok = tüm nesne). Bu metot `const`'tır.
- `head(bucket, key)`: `ObjectInfo`, senkron.
- `remove(loop, bucket, key, callback)`: bir nesneyi siler.
- `list(bucket, prefix, after, limit)`: key'i `prefix` ile başlayan nesneler, key sırasına göre, varsayılan limit 1000. Bir sayfada en çok 10000 nesne olur. Limit 0 ise `next`'i olmayan boş bir sayfa gelir.
- `begin_upload(loop, bucket, key, options, callback)`: multipart upload başlatır, bir upload id'si verir.
- `find_upload(upload)`: açık bir upload hakkında bilinenler, senkron. Yazma hakkını tek başına id verir; bu yüzden id'leri başkasından alan bir çağıran, upload'un hangi bucket'a ve key'e ait olduğunu buradan sorar.
- `uploads(bucket)`: bir bucket'ın açık upload'ları, senkron.
- `put_part(loop, upload, number)`: tek bir parça için bir `ObjectWriter` (bir parça asla log içinde inline saklanmaz). Numaralar 1 ile 10000 arasındadır. Aynı numarayı tekrar yazmak eski parçanın yerini alır. Bütün parçalar birlikte en çok `max_object_size` tutar.
- `complete_upload(loop, upload, parts, callback)`: parçaları verilen sırayla birleştirir, hiçbir bayt kopyalanmaz.
- `abort_upload(loop, upload, callback)`: upload'u ve parçalarını unutur.
- `changes(after, limit)`: bir sıra numarasından sonraki değişiklikler, replikalar için. Varsayılan `limit` 1000'dir, bir çağrı en çok 10000 verir: hiçbir şey gelmeyene kadar sonuncudan sonrasını yeniden iste.
- `compact(loop, live_below, callback)`: çoğunlukla çöp olan segment'leri birer birer yeniden yazar. `live_below` bir orandır, örneğin 0.5. Kopyaları diske sığmayan bir segment olduğu gibi kalır; bu yüzden yapılacak bir şey kalmazsa cevap `NoSpace` olur. Okunmayan kayıt bulan bir depo, yeniden açılana kadar `Corrupt` cevaplar: onların gösterdiği baytlar çöp gibi görünür ama hâlâ gerekebilir.
- `snapshot(loop, callback)`: logun yerine bir snapshot koyar. Deponun kendi thread'inde çalışır, bu sırada okuma ve yazma sürer.
- `stats()`: bir panel için sayılar.

### `src/checksum.hpp` — sağlama toplamı bildirimleri

Namespace `kura::detail`. OpenSSL türü `evp_md_ctx_st`'yi forward declare eder, böylece OpenSSL header'ları bu header'ın dışında kalır.

#### `crc32c(bytes, crc = 0)`
CRC-32C (Castagnoli). Her chunk, her log kaydı ve snapshot bir tane taşır; böylece okurken bozulmuş bir bit bulunur. Daha fazla bayt üzerinde devam etmek için önceki sonucu `crc` olarak ver.

#### `crc32c_join(first, second, second_size)`
Art arda duran iki parçanın checksum'ı, her birinin kendi checksum'ından. Snapshot buna ihtiyaç duyar: başlığındaki bir sayı ancak geri kalanı yazıldıktan sonra bilinir.

#### `class CrcJoiner`
Aynı boyda birçok parçanın checksum'ını, parça başına birkaç tablo okumasıyla birleştirir. `CrcJoiner(size)` tabloları kurar, `join(first, second)` bir parça daha ekler. `seal_chunk` kullanır; böylece blok checksum'ları olan bir chunk için baytların üzerinden iki kez değil bir kez geçilir.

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
Genel fonksiyon. x86-64'te `__builtin_cpu_supports("sse4.2")` değerini bir kez denetler (fonksiyon-yerel static) ve donanım ya da tablo sürümünü seçer. Çağıranlar: `chunk.cpp` (`seal_chunk`, `decode_blocks`), `engine.cpp` (`frame`, `SnapshotTask`, `decode_snapshot`, `replay`) ve `io.cpp` (okuma).

#### `kura::detail::crc32c_join`
CRC toplanabilir: ilk checksum, ikinci parçanın bayt sayısı kadar sıfırın üzerinden taşınır, sonra ikincisi xor ile eklenir. `crc32c` değeri iki ucunda tersler; fonksiyon bu yüzden sıfırların etrafında onu geri çevirir.

#### `CrcJoiner::CrcJoiner(size)`, `CrcJoiner::join`
Sıfırların üzerinden geçiş doğrusaldır, 32 bitin her birine ne olduğunu bilmek yeter. Constructor her bit için `crc32c_join` çağırır ve 256 girdili 4 tablo doldurur, `join` 4 tablo okumasıdır.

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
- `view()`: aynısı ama kopyasız, buffer'ın içini gösterir. Replay bunu küçük nesnelerin chunk'ları için kullanır.
- `ok()`: herhangi bir hatadan sonra false.
- `done()`: tüm baytlar tüketildiğinde true (`decode_snapshot` tarafından katı davranmak için kullanılır).
- `take(size, fallback)` (private): sayı fonksiyonlarının ortak okuyucusu.

### `src/chunk.hpp`, `src/chunk.cpp` — bir chunk segment'te nasıl durur

```
[magic u32][uzunluk u32][baytların crc32c'si u32][baytlar ...][yalnızca 64 KiB üstünde: magic "KHHB" u32][her 16 KiB bloğun crc32c'si u32 ...][bu ekin crc32c'si u32]
```

#### `kChunkHeader` (12), `kInlineLimit` (64 KiB), `kBlockSize` (16 KiB)
Başlık boyutu, log kaydında taşınan en büyük nesne ve büyük bir chunk'ın kendi checksum'ı olan parçası.

#### `blocks_size(length)`
Bu uzunlukta bir chunk'ın arkasında blok checksum'larının tuttuğu yer. `kInlineLimit`'e kadar sıfırdır: böyle bir chunk bütün okunur.

#### `chunk_space(length)`
Başlık, baytlar ve blok checksum'ları: bir chunk'ın segment'te tuttuğu her şey. `count_chunks`, `allocate` ve compaction bununla sayar.

#### `seal_chunk(chunk)`
Başta başlık için yer, sonra baytlar olan bir string alır. Başlığı doldurur, blok checksum'larını ekler ve baytların checksum'ını döndürür. Chunk'ınki bloklarınkinden birleştirilir. `WriterCore::flush` ve `CompactTask::copy` kullanır; yani compaction eski chunk'lara blok checksum'ı kazandırır.

#### `decode_blocks(behind, length, crc)`
Bir chunk'ın arkasında durandan blok checksum'ları. Orada başka bir şey varsa boştur, örneğin bunları yazmayan bir sürümün chunk'ında. Ekin checksum'ı chunk'ınkinden başlar, bu yüzden başka bir chunk'ın eki asla uymaz.

Kura'nın eski bir sürümü yeni chunk'ları bunların hiçbirini bilmeden okur: `Location`'a göre gider, başlığa ya da baytların arkasına bakmaz.

### `src/worker.hpp`, `src/worker.cpp` — `Worker`, kendi thread'inde bir loop

#### `Worker::Worker()`
Bir `Loop`'u (64 girdi) ve işi olmayan saatlik bir timer'ı olan bir thread başlatır, çünkü yalnızca post `run()`'ı ayakta tutmaz. Loop hazır olana kadar bekler. Loop kurulamazsa `std::system_error` constructor'dan çıkar.

#### `Worker::~Worker()`
Timer'ı bir post ile durdurur. Loop, kernel'de ona ait hiçbir şey kalmayana kadar döner; böylece hiçbir yazma ya da rename yarıda kalmaz ve thread join edilir. Son sahip loop'un kendi üzerindeki bir fonksiyonsa thread detach edilir, bir thread kendini bekleyemez.

#### `Worker::loop()`
Loop. Diğer thread'ler ona yalnızca `post` edebilir.

### `src/engine.hpp` — motor türleri (`engine.cpp` ile birlikte oku)

Bu dosya, bu parçanın dosya listesinde adıyla yoktur ama `engine.cpp`'nin sözleşmesidir; bu yüzden parçaları burada anlatılır. Hepsi `kura::detail` içindedir.

#### `failing_syncs` (inline atomic int)
Testler bunu, o kadar sayıda dosya fsync'inin başarısız bildirmesi için ayarlar; sayfalarını kaybetmiş bir disk gibi. Deponun kendisi bunu asla ayarlamaz. `sync_all` içinde okunur.

#### `room_of_disk`, `log_tries`, `before_step`
Testlerin diğer kancaları. `room_of_disk` (sıfırın altında: diske sor), `has_room`'un inandığı boş yerdir. `log_tries` (60), bir log kaydının kaç başarısız denemesini çağıranın bekleyeceğidir. `before_step`, nesnelerin üzerindeki bir gezintinin her adımından önce, kilit boştayken çalışır.

#### `kChunkHeader` (12), `kInlineLimit` (64 KiB), `kInlineWeight` (16)
`kChunkHeader` ve `kInlineLimit`, `chunk.hpp` içindedir. Sabitler tablosuna bak.

#### `Location`
Bir chunk'ın yeri: `segment` id'si, `offset` (başlığın ötesini gösterir), `length`, `crc`. `operator==` vardır.

#### `Object`, `Part`, `Upload`
`Object`, `ObjectInfo` ile chunk listesidir. Bellekteki bir nesne hiç değişmez: `ObjectMap`, `shared_ptr<const Object>` tutar, yeni sürüm eskisinin yerini alır ve elinde bir tane tutan onu kilitsiz okuyabilir. `Part`; `size`, 32 baytlık SHA-256 `hash` ve chunk'lardır. `Upload`; bucket, key, seçenekler, numaradan `Part`'a bir map, `bytes` (parçaların tuttuğu) ve `used` (en son ne zaman parça yazıldığı) taşır.

#### `Cursor`
Bütün nesnelerin üzerindeki bir gezintide bir yer: sonuncunun bucket'ı ve key'i. `next_objects` onun arkasından devam eder.

#### `Segment`
Bir segment dosyası: `id`, `path`, `file`, `size` (verilen bayt), `live` (nesnelerin ve parçaların hâlâ kullandığı bayt), `upload_refs` (parça chunk'ları; compaction böyle bir segment'e dokunmaz), `leases` (buraya yazan ve bitirmeyen writer'lar). Sayıları engine mutex'i korur.

#### `Lease`
Bir writer'ın tuttuğu koruyucu (guard). O var olduğu sürece segment'i compact edilemez. Destructor'ı `Engine::release` çağırır.

#### `LogFile`
Bir log dosyası: `first` (numarası), `path`, `file`, `size`, `last_sequence`. Son sıra numarasını kapsayan bir snapshot onu çöp yapar.

#### `LogWrite`
Loga giden bir kayıt: dosya sarmalayıcısı (şu an yazan loop'un), kayıt baytları, log, `file_offset`, `start`/`end` (sanal konumlar), çağıranın loop'u, callback, `answered` (çağıran hatasını aldı, denemeler onsuz sürüyor), `tries`, yeniden deneme `timer`'ı (keeper'ın loop'unun).

#### `Allocation`
`allocate` sonucu: segment, başlığın `offset`'i ve bir `Lease`.

#### `SyncWaiter` ve `SyncState`
`SyncWaiter`; bir loop, ihtiyaç duyduğu konum veya generation ve bir callback'tir. `SyncState`; `durable` (buraya kadar her şey diskte), `running` ve bekleyenleri (waiters) tutar. İki durum vardır: `log_sync_` ve `data_sync_`.

#### `enum class RecordType`
`CreateBucket=1`, `DropBucket=2`, `Put=3`, `Delete=4`, `BeginUpload=5`, `PutPart=6`, `AbortUpload=7`, `CompleteUpload=8`, `Relocate=9`, `PutInline=10`. Bu sayılar diskte durur. Asla yeniden numaralandırma.

#### `Repair`
Bir replay'in logda bulduğu chunk: segment, başlık offset'i ve okunmakta olan logun içindeki başlık+veriye bir view. Açma adımı bunları bir sonraki logu okumadan geri yazar, çünkü segment bir elektrik kesintisinde onları kaybetmiş olabilir.

#### `WriterCore` ve `ReaderCore`
`ObjectWriter` ve `ObjectReader`'ın arkasındaki ortak durum. Metotları `io.cpp` içinde tanımlanır (2. bölüm). Yazıcının alanları: `dropped`, `busy`, `finished`, bekleyen `chunk`, `inline_chunk`, toplanan `chunks` ve `leases`, süren bir `Sha256`, `size` ve `generation`. Okuyucununkiler: `object`, aralığının `segments`'leri, `position`, `end`, geçerli chunk'ın `index`'i ve `start`'ı ve baytlarının `cache`'i.

#### `Engine` sınıfı
`enable_shared_from_this`'ten türer. Genel API `Store`'u yansıtır, ayrıca `close` ve yazıcılar için yardımcılar vardır (`allocate`, `mark_written`, `sync_data`, `commit_put`, `commit_part`, `release`). Private: `commit`, `write_log`, `logged`, `retry_log`, `apply`, `count_chunks`, `place_object`, `drop_object`, `find_object`, `hold_segments`, `next_objects`, `has_room`, `old_uploads`, `abort_uploads`, `remember`, `request_log_sync`, `run_data_sync`, `run_log_sync`, `finish_sync`, `open_segment`, `open_log`, `decode_snapshot`, `replay`, `maybe_snapshot`, `start_snapshot`, `on_keeper`. Friend'ler `OpenTask` (`open.cpp` içinde), `SnapshotTask` ve `CompactTask`.

### `src/engine.cpp` — motor

#### Üstteki sabitler
Formatlar (`kSnapshotMagic`, `kSnapshotVersion`, `kSnapshotHeader`, `kRecordHeader`, `kRecordPrefix`), sınırlar (`kMaxKeySize`, `kMaxMetadataSize`, `kMaxPartNumber`, `kMaxPage`, `kMaxChangeBytes`), beklemeler (`kLogRetryEvery`, `kSnapshotRetryAfter`), bir adımın boyutları (`kSnapshotPiece`, `kStepObjects`, `kStepChunks`, `kBatchMoves`, `kBatchBytes`) ve yedek alanın payları (`kRecordShare`, `kKeeperShare`, `kSmallDiskShare`). Tabloya bak.

#### Anonim namespace yardımcıları

##### `fail(error)`
`std::unexpected(error)` döndürür. Hata dönüşlerini yazmanın kısa yolu.

##### `now_ms()`
`system_clock`'tan milisaniye cinsinden unix zamanı. Multipart nesnelerin `created_ms` değeri için kullanılır.

##### `records_behind(bytes, last)`
Bir logun, replay'inin durduğu yerin arkasında kalanındaki sağlam kayıtları sayar. Her bayta olası bir başlangıç diye bakar. Yalnızca uyan bir uzunluğu, var olan bir türü ve `last`'tan az sonra gelen bir sıra numarası (`kMostMissing`, yaklaşık bir milyon) olan bir yerin checksum'ı hesaplanır; tutan sayılır ve arama onun arkasından devam eder. Sıfırlar ve yarım bir kayıt 0 verir.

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

##### `valid_chunks(chunks)`
Bu yerleri bir depo vermiş olabilir mi: son olası numara olmayan bir segment numarası, 0'dan büyük bir uzunluk, chunk başlığının arkasında bir offset ve taşmayan bir son. Her kayıt ve snapshot'taki her nesne için denetlenir.

##### `encode_object(out, object)` / `decode_object(in)`
Bucket, key, size, etag, seçenekler (tür ve metadata), `created_ms`, chunk'lar. Sıra numarası dahil değildir, kaydı o taşır (snapshot onu her nesneden sonra elle ekler).

##### `encode_part(out, part)` / `decode_part(in)`
Size, metin olarak 32 baytlık hash, chunk'lar. Saklanan hash 32 bayt değilse hash sıfır kalır.

##### `info_of(id, upload)`, `etag_of(upload, numbers)`
Bir upload'un `UploadInfo`'su ve bu parçalardan oluşan bir nesnenin etag'i: parça hash'lerinin SHA-256'sının hex'i, bir tire ve parça sayısı.

##### `grows(type)`, `weight_of(record_bytes, inline_bytes)`
Bir kayıt depoyu büyütür mü (yeni bucket, nesne, upload ya da parça) ve bir kayıt sonraki snapshot'a ne kadar sayılır.

##### `frame(type, sequence, payload)`
Bir log kaydı kurar: gövdenin `u32` uzunluğu, gövdenin `u32` CRC-32C'si, sonra gövde = tür baytı + `u64` sıra numarası + payload. Yırtılmış (yarım yazılmış) bir kayıt CRC'de başarısız olur ve replay orada durur.

##### `random_id()`
`std::random_device`'tan 16 rastgele bayt, 32 hex karakter olarak. Upload id'si olarak kullanılır.

##### `sync_all(loop, fds, done)`
Bir loop üzerinde bir dosya tanımlayıcı (file descriptor) listesini (`std::vector<int>`) fsync eder ve hepsi bitince `done(true/false)`'u bir kez çağırır. Geçici `File` sarmalayıcılarına sahip olan ortak bir `Round` oluşturur (fd'ye sahip değiller: `false` argümanı), böylece callback'leri çalışana kadar yaşarlar. Ayrıca testler hata enjekte edebilsin diye `failing_syncs`'i okur. Boş bir liste hemen `done(true)` çağırır.

##### `sync_folder(loop, folder, done)`
Klasörün zaten açık bir `File`'ını alır (yol değil), fd'sini sahip olmayan bir `File` içine sarar ve `sync(callback, false)` çağırır. `false`, Tsunagi'nin `File::sync` fonksiyonunun `data_only` bayrağıdır (varsayılan `true`); yani yalnızca veriyi değil, tam bir sync ister. `done(true/false)` çağırır. Yeni ya da kaldırılmış bir dosya adının çökmeden sağ çıkması için gereklidir. Çağıranlar: `open_segment` (data klasörü), `open_log` (log klasörü), `snapshot` (kök klasör), `CompactTask::remove` (data klasörü).

#### `kura::detail::is_full(problem)`
Bir yazma yer olmadığı için mi başarısız oldu: `ENOSPC`, `EDQUOT` ya da `EFBIG`.

#### `kura::detail::run_on(target, current, function)`
Hedef mevcut loop ise hemen çağırır. Aksi halde `target->post(function)` yapar. Callback'leri çağıranın verdiği loop üzerinde teslim etmek için kullanılır.

#### `Lease::~Lease()`
`engine->release(*segment)` çağırır.

#### `Engine::Engine(options)`
Seçenekleri saklar ve iki `Worker` thread'i başlatır. `syncer_` fsync turlarını çalıştırır: çağıranın loop'u kendi işi bitince durabilir, o zaman diğer loop'ların bekleyenleri hiç yanıtlanmazdı. `keeper_` snapshot'ları çalıştırır: onları bir commit başlatır ve ne çağıran ne de fsync'ler bütün nesneleri bekler. Yer bulamayan log kayıtlarını da o yeniden dener. Bir loop kurulamazsa `std::system_error` fırlatır.

#### `Engine::~Engine()`
Kendine ait bir işi yoktur: üyeler iki thread'i bitirir (bunun onlardan birinin üzerinde çalıştığı durum için `Worker::~Worker`'a bak). `close` daha önce `Store` tarafından çağrılmıştır.

#### `Engine::close()`
`Store::~Store` çağırır. `keeper_`'ı kilit altında dışarı alır ve kilidin dışında bitirir. Süren bir snapshot sonraki adımında durur, `on_keeper` hâlâ gelenleri bırakır. Yer bekleyen bir log kaydından vazgeçilir: daha sonra yazılsa, başka bir deponun çoktan okuduğu bir loga ulaşabilirdi. Kernel'deki deneme önce biter, sonra çağıranı ve arkasındakiler `Io` alır. Çağrıdan sonra depo klasöründe kendi kendine hiçbir iş yapmaz, başka bir depo onu hemen açabilir. Hâlâ açık olan yazıcılar bitirebilir.

#### `Engine::on_keeper(function)`
Keeper'a post eder ya da depo kapandıysa fonksiyonu bırakır. Sync'lerin yanıtları bir snapshot'a bu yoldan gider.

#### `Engine::has_room(bytes, share)`
Disk bu kadar bayt daha alır mı ve yedek alanın bir kısmı boş kalır mı. Diske `fstatvfs` ile sorar (sorulamayan bir disk reddedilmez). Yedek alan `keep_free`'dir, küçük bir diskte yirmide biri, ve `share`'e bölünür: yeni nesnelerin chunk'ları için 1, yeni şeylerin kayıtları için 2, snapshot ve compaction için 4. Silme, taşıma ve tamamlanan upload kayıtları sormaz, yeri geri veren onlardır.

#### `Engine::options()`
Seçenekleri döndürür.

#### `Engine::release(segment)`
Kilitler ve `segment.leases`'i azaltır. `Lease`'in destructor'ından çağrılır.

#### `Engine::count_chunks(chunks, sign, upload)`
Her chunk'ın segment'inin `live` bayt sayısını `sign * chunk_space(length)` kadar ayarlar. `upload` true ise `upload_refs`'i de değiştirir. Eklerken (`sign > 0`) ayrıca `next_segment_`'i görülen her segment numarasının üzerine çıkarır; böylece log'un andığı bir numara, compaction dosyayı kaldırmış olsa bile yeni bir segment için asla yeniden kullanılmaz. Segment'i bilinmeyen bir chunk atlanır. Çağıranlar: `apply`, `place_object`, `drop_object`, `decode_snapshot`.

#### `Engine::remember(kind, sequence, bucket, key)`
`changes_` deque'una ekler. `kept_changes`'ten fazla girdi varsa ya da adları `kMaxChangeBytes`'tan fazla tutuyorsa en eskiler atılır ve `changes_floor_` atılanın sıra numarası olur. `changes()` bu tabanı `TooOld` demek için kullanır.

#### `Engine::place_object(objects, object)`
Bir nesneyi `shared_ptr<const Object>` olarak map'ine koyar: chunk'larını ekler, eski sürümü bırakır ve `stats()` için `object_count_` ile `object_bytes_`'ı tutar.

#### `Engine::drop_object(objects, object)`
Bir nesneyi çıkarır: chunk'larını geri verir ve sayıları düşürür.

#### `Engine::apply(type, sequence, payload)`
Bir kayıt yüzünden belleği değiştiren tek yer. Canlı commit'ler (kilit altında) ve log replay'i için çalışır. Önce çözer: hiçbir deponun yazmış olamayacağı bir kayıt (çok kısa, bir chunk için olanaksız bir yer, bilinmeyen bir tür) hiçbir şeyi değiştirmez ve false verir, açma o zaman `Corrupt` ile durur.

Bir snapshot depo çalışırken yazılır, bu yüzden bir replay değişikliği snapshot'ta zaten olan bir kayda rastlayabilir. Bir kez daha uygulanınca aynı bellekte bitmelidir ve yapılacak bir şey kalmasa bile `remember` çalışır.
- `CreateBucket`: boş bucket'ı oluşturur ve hatırlar.
- `DropBucket`: içindekileri bırakır (burada yalnızca aynı adlı daha sonraki bir bucket'ı gören bir snapshot'ın nesneleri olur), siler ve hatırlar.
- `Put`, `PutInline`: hatırlar ve `place_object`. `PutInline` chunk baytlarını da taşır: replay sırasında nesnenin tek chunk'ı varsa ve saklanan baytların boyu doğruysa bunlar `repairs_`'e gider, açma onları segment'e geri yazar.
- `Delete`: key varsa `drop_object`, ve hatırlar.
- `BeginUpload`: id'si altında yeni bir `Upload` saklar, bir snapshot'ın onun altında zaten tuttuğu parçalar önce geri verilir.
- `PutPart`: upload varsa o numaralı eski parçayı çıkarır, yenisini ekler (upload ref'i olarak sayılır), saklar.
- `AbortUpload`: tüm parçaları çıkarır ve upload'u siler.
- `CompleteUpload`: id'yi, parça numaralarını ve nesneyi okur. Upload yoksa snapshot onu tamamlanmış görmüştür: yalnızca hatırlar. Replay sırasında parçaları eksik olan ya da parçaları etag'ini vermeyen bir nesne dışarıda kalır ve upload elindekini tutar. Aksi halde bütün parça chunk'larını nesnenin chunk'larına ekler (kopya yok), parça ref'lerini çıkarır, upload'u siler, bir Put hatırlar ve `place_object`.
- `Relocate`: compaction'ın yaptığı taşımaların listesi. Bir nesnenin taşımaları art arda gelir: nesne bir kez kopyalanır, eskisinin yerine konur ve yeni konumlarını alır. Bucket ya da nesne yoksa, sıra numarası kayıttaki sürümden farklıysa, indeks aralık dışındaysa ya da geçerli chunk kayıttaki "from" değilse taşıma atlanır.

#### `Engine::commit(loop, type, payload, check, after_apply, callback, inline_bytes)`
Ana yazma yolu. Depoyu büyüten bir kayıt, disk neredeyse doluysa `NoSpace` ile reddedilir. Tek bir kilit altında: depo `broken_` ise, `stalled_` ise (bir log yazması yeniden deneniyor) ya da log yoksa `Io` ile reddeder; aksi halde `check()` çalışır (belirli bir hatayla reddedebilir). İzin verilirse: sonraki sıra numarasını alır, `apply` çağırır, `after_apply` çağırır (yeni `ObjectInfo`'yu bellekten okumak için kullanılır), çerçevelenmiş (framed) kaydı kurar, mevcut logda yerini ayırır (`log->size`, `log_position_`), onu `log_writes_` içine kaydeder ve `log_since_snapshot_`'a ekler (inline baytlar `kInlineWeight` kat daha az sayılır). Sonra, kilidin dışında (callback'ler kilit altında asla çalışmaz, çünkü motoru tekrar çağırabilirler), ya reddi yanıtlar ya da bir `LogWrite` işi yapıp `write_log` çağırır. Not: bellek, disk yazmasından önce değiştirilir; bu yüzden sonradan olan bir hata depoyu bozuk (broken) işaretler.

#### `Engine::write_log(job, loop)`
Kaydı sabit offset'ine bir loop üzerinde yazar: ilk deneme için çağıranın loop'u, diğerleri için keeper'ın loop'u. Callback `logged`'a gider. Motorun canlı kalması için ona bir `shared_ptr` tutar.

#### `Engine::logged(job, loop, problem)`
Bir log yazmasının sonucunu işler.

Başarısız bir yazma bir saniye sonra aynı yere yeniden gider (`retry_log`) ve sonraki kayıtlar yanıtsız kalır, çünkü bir yeniden başlatma bir deliğin ötesini okuyamaz. Bu sırada `stalled_` 0'ın üstündedir ve yeni commit'ler reddedilir. `log_tries` denemeden sonra kimse daha fazla beklemez: çağıran ve bu kaydın arkasındaki herkes `NoSpace` alır. Değiştirdikleri yine de kalmış olabilir, bir çökmeden sonraki gibi. Yeri olmayan bir yazma sonsuza kadar denenir; disk yer açar açmaz depo yeniden başlatılmadan değişiklik almaya devam eder. Başka her hata `log_tries` denemeden sonra biter: `broken_` ayarlanır, bütün log sync bekleyenleri ve çağıran `Io` alır.

Başarılı bir yazma duraklamayı kaldırır, `log_writes_`'ten çıkar, `log_written_`'i günceller (hâlâ havadaki ilk konum ya da son) ve log dosyasını kirli işaretler. Sonra çağıran kendi loop'unda `request_log_sync` ile, callback'inden sonra `maybe_snapshot` ile devam eder. Çağıranı çoktan ayrılmış bir kayıt yalnızca arkasındakiler için bir tur başlatır.

#### `Engine::retry_log(job, loop)`
Keeper'ın loop'unda çalışır, çağıranın loop'u o zamana kadar gitmiş olabilir. Job'un timer'ını kurar, timer yalnızca weak pointer tutar.

#### `Engine::request_log_sync(loop, end, callback)`
Log `end`'e kadar kalıcı (durable) olana dek bekler. `options_.sync` false ise hemen yanıtlar. Kilit altında: zaten kalıcıysa yanıtlar; bozuksa `Io` ile yanıtlar (başarısız bir fsync'ten sonra bir sonraki, çekirdeğin attığı sayfalar için "evet" diyebilir; bu yüzden yeni hiçbir söz verilmez); aksi halde bir bekleyen kuyruğa alır ve çalışan bir tur yoksa `run_log_sync`'i sync loop'una post ederek bir tur başlatır. Bu sayede birçok yazma tek bir fsync'i paylaşır. `end`'den önceki bir kayıt yer bekliyorsa ve çağıranı vazgeçtiyse yanıt hemen `NoSpace` olur.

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

#### `Engine::allocate(loop, bytes, share, callback)`
Mevcut segment içinde `bytes` için yer verir: offset = mevcut boyut, boyut büyür, `leases++` ve bir `Lease` yerinde kurulur (geçici bir nesne, destructor'ında serbest bırakırdı). Sığmazsa (ya da segment yoksa), istek `room_waiters_` içine park edilir ve `open_segment` başlar (yalnızca bir kez, `opening_segment_` ile korunur); yeni segment var olduğunda bekleyenler `allocate`'i yeniden dener. Açma başarısız olduysa `Io` alırlar. Callback kilidin dışında çalışır. Diskte yer yoksa (`share` ile `has_room`) önce `NoSpace` verir. Boş bir segment her chunk'ı alır, `segment_size`'dan büyük olanı da: öncekinden küçük segment'lerle açılan bir depo eski chunk'larını yine taşıyabilmelidir.

#### `Engine::open_segment(loop)`
Sonraki segment id'sini alır, `data/<id>.seg` dosyasını `exclusive` ile oluşturur (bir dosyayı asla yeniden kullanmaz), data klasörünü fsync eder (henüz hiçbir şey içine işaret etmeden bir çökme olursa bile ad sağ çıkmalıdır), sonra onu `segments_` içine kaydeder ve `current_` yapar. Sonra tüm bekleyenleri true ya da false ile uyandırır.

#### `Engine::open_log(loop, done)`
`log/` içindeki yeni bir log dosyası için aynısı: sonraki numara, exclusive oluşturma, log klasörünü fsync, sonra `logs_`'a ekler ve onu mevcut `log_` yapar. `snapshot` ve (2. bölüm) open tarafından kullanılır.

#### `Engine::create_bucket`
Adı doğrular (`InvalidName`), sonra `BucketExists` ve `max_buckets` (`TooMany`) denetimiyle bir `CreateBucket` kaydını `commit` eder.

#### `Engine::drop_bucket`
Önce boş bir bucket'ın açık upload'larını unutur (`abort_uploads`): ondan uzun yaşayan biri, nesnesini aynı adlı daha sonraki bir bucket'a koyabilirdi. Sonra bir denetimle `DropBucket` kaydını commit eder: `BucketNotFound`, ya da nesnesi olan veya bu arada bir upload başlayan bir bucket için `BucketNotEmpty`.

#### `Engine::buckets()`
Kilitler ve bucket adlarını listeler.

#### `Engine::put(loop, bucket, key, options)`
Key'i ve seçenekleri (`InvalidName`) ve bucket'ın var olduğunu (`BucketNotFound`) denetler, sonra bir `WriterCore` kurar ve bir `ObjectWriter` döndürür. Henüz disk işi yok. Bucket, commit zamanında tekrar denetlenir.

#### `Engine::put_part(loop, upload, number)`
Numara 0 ya da `kMaxPartNumber`'dan büyükse `InvalidPart`, bilinmiyorsa `UploadNotFound`. Upload'un bucket'ını ve key'ini, `upload` ve `number` alanları dolu bir `WriterCore`'a kopyalar (onu parça yazıcısı yapan budur) ve upload'un kullanıldığını not eder.

#### `Engine::commit_put(loop, object, callback, inline_chunk)`
Nesneyi (inline ise chunk baytlarını da) encode eder ve bir `Put` ya da `PutInline` kaydı commit eder. Denetim, bucket'ın hâlâ var olmasıdır. `after_apply`, saklanan `ObjectInfo`'yu (gerçek sıra numarasıyla) bir sonuca kopyalar. Callback o bilgiyi ya da hatayı alır. `WriterCore::finish` tarafından çağrılır.

#### `Engine::commit_part(loop, upload, number, part, callback)`
Bir `PutPart` kaydı commit eder. Denetim, upload'un hâlâ var olması ve parçalarının birlikte, bu numaranın eskisi yerine bununla, `max_object_size` içinde kalmasıdır (`TooLarge`). Callback yalnızca `size` ve `etag` (parça hash'inin hex'i) taşıyan bir `ObjectInfo` alır.

#### `Engine::get(loop, bucket, key, range)`
Nesneyi bulur (`find_object`) ve onunla kilitsiz çalışır: aralığı denetler (`offset > size` ya da `length > size - offset` ise `InvalidRange`, taşmayı önleyecek biçimde yazılmıştır), aralığın başladığı chunk'ı bulur ve chunk'ların toplamını nesnenin boyutuyla karşılaştırır (`Corrupt`). Sonra `hold_segments` aralığın segment'lerini alır. Compaction iki kilit arasında nesneyi taşıyabilir, bu yüzden eksik bir segment yeniden bakmak demektir: ancak yine aynı nesne gelirse `Corrupt` olur. Bir `ObjectReader` döndürür.

#### `Engine::find_object(bucket, key)`
Kilit altında: `BucketNotFound`, `NotFound` ya da paylaşılan nesne.

#### `Engine::hold_segments(reader)`
Kilit altında: okuyucuya aralığındaki her segment için bir `shared_ptr` verir; böylece compaction ya da silme dosyayı elinden alamaz. Bir segment yoksa ya da aralıktaki bir chunk'tan önce bitiyorsa false.

#### `Engine::next_objects(cursor)`
Bütün nesnelerin üzerindeki bir gezintinin sonraki adımı: bir bucket'ın en çok `kStepObjects` nesnesi (çok chunk'ları varsa daha az, `kStepChunks`). Kilit yalnızca pointer'ları toplamak için tutulur. Gezinti son key'in arkasından sürer; hep orada olan her nesneyi görür, bu arada gelen ya da gideni görebilir ya da kaçırabilir. Snapshot ve compaction kullanır.

#### `Engine::head(bucket, key)`
`BucketNotFound`, `NotFound` ya da bilgi.

#### `Engine::remove(loop, bucket, key, callback)`
Bir `Delete` kaydı commit eder; denetim `BucketNotFound` ya da `NotFound` verir. Chunk'lar yalnızca çöp olur; diski compaction boşaltır.

#### `Engine::list(bucket, prefix, after, limit)`
Nesneler sıralı bir map'tedir. `lower_bound(prefix)`'ten, ya da `after` verildiyse `upper_bound(after)`'dan başla (`after`, `prefix`'ten küçükse prefix'ten başla). Key'ler prefix ile başladığı sürece ilerle, en çok `kMaxPage` nesne. Kilit altında yalnızca pointer toplar. Sayfa doluysa ve bir nesne daha varsa `next` sayfanın son key'idir. Örnek: key'ler a1,a2,a3, limit 2: ilk sayfa [a1,a2] next "a2"; after "a2" ile ikinci çağrı [a3] verir ve next yoktur. Limit 0, `next`'i olmayan boş bir sayfa verir: devam edilecek bir key yoktur.

#### `Engine::begin_upload(loop, bucket, key, options, callback)`
Key'i ve seçenekleri doğrular. `max_uploads` sınırına gelindiyse önce `upload_lifetime`'dan eski upload'ları unutur. Sonra rastgele bir id üretir, bir `BeginUpload` kaydı commit eder (denetim: bucket var ve bir upload daha sığıyor, yoksa `TooMany`) ve id ile yanıt verir.

#### `Engine::old_uploads()`, `Engine::abort_uploads(loop, ids, then)`
`upload_lifetime` boyunca parça almayan upload'ların id'leri ve bir listesini unutmanın yolu: bütün `AbortUpload` kayıtları birden, tek bir fsync'i paylaşırlar, sonra `then` çalışır.

#### `Engine::find_upload(upload)`, `Engine::uploads(bucket)`
Bir upload hakkında (`UploadNotFound`) ve bir bucket'ın hepsi hakkında bilinenler.

#### `Engine::complete_upload(loop, upload_id, numbers, callback)`
İlk geçiş kilit altında nesneyi commit etmeden kurar: hatalar `UploadNotFound`, `InvalidPart` (boş liste, eksik parça ya da tekrarlanan numara) ve `TooLarge`. Parça boyutlarını toplar, her parçanın boyutunu ve hash'ini not eder ve etag'i `etag_of`'tan alır (S3 gibi). İçerik türünü ve metadata'yı kopyalar, `created_ms`'i ayarlar. Sonra bir `CompleteUpload` kaydı commit eder. Parçalar ikisi arasında değişebilir, bu yüzden commit her parçanın boyutunu ve hash'ini kendi kilidi altında yeniden karşılaştırır: o zamandan beri değiştirilmiş bir parça `InvalidPart` verir ve çağıran upload'u yeniden tamamlayabilir. Chunk listesi burada kurulmaz: `apply` parçaların chunk'larını birleştirir. Etag bu yüzden tüm baytların hash'i değildir.

#### `Engine::abort_upload(loop, upload, callback)`
`AbortUpload` commit eder; denetim `UploadNotFound` verir.

#### `Engine::changes(after, limit)`
`after < changes_floor_` ise `TooOld`. Aksi halde sıra numarası `after`'dan büyük en çok `limit` (ve `kMaxPage`) değişiklik, sırayla. Başlangıç ikili aramayla bulunur.

#### `Engine::stats()`
Kilit altında: sürekli tutulan sayılar (`object_count_`, `object_bytes_`), map'lerin boyutları ve segment boyutlarının toplamı. Segment'lerin üzerinden geçer, nesnelerin değil.

#### `Engine::decode_snapshot(bytes)`
Çok kısaysa, sondaki CRC eşleşmiyorsa, magic/sürüm farklıysa ya da bir nesne veya parçanın olanaksız bir yeri varsa false. `sequence_`, `snapshot_sequence_`, `changes_floor_` (en az `sequence_`, çünkü değişiklik listesi snapshot'ta değildir), `next_segment_` ve bütün bucket'ları, nesneleri (chunk'ları sayarak) ve upload'ları geri yükler. Bir bucket her seferinde birkaç nesneyle birçok kez gelir, parçaları toplanır. Yalnızca decoder `ok()` ve `done()` ise (her bayt tüketildi) true döner. False dönünce açma motoru bırakır.

#### `Engine::replay(bytes, log)`
Bellekteki bir log dosyasının üzerinden geçer. Her kayıt: en az başlık+önek baytı, akla yatkın bir uzunluk ve eşleşen bir CRC ister, yoksa durur (yırtık bir kuyruk). Geçerli `sequence_`'e eşit ya da ondan küçük kayıtlar atlanır (snapshot onları zaten içerir) ama yine de `log.last_sequence`'i yükseltir. Diğerleri numaralarını `count_hole`'a söyler, `apply`'dan geçer, `sequence_`'i ayarlar ve sonraki snapshot'a sayılır; böylece sık başlayan bir depo her logu tutmaz. `apply` onarımları toplasın diye döngü boyunca `replaying_` true'dur. `apply` bir kaydı reddettiyse false: kayıt sağlamdı ama onu hiçbir depo yazmadı. Durduğu yerin arkası için `records_behind`'a sorar. Bir logun sonundaki yarım kayıt, bir çökmenin bıraktığı şeydir ve bir şey söylemez. Bozuk bir kaydın arkasındaki sağlam kayıtlar `unread_records_` içinde sayılır ve okunmaz, çünkü biri bozuk olanın üzerine kurulu olabilir; log `torn` diye işaretlenir ve sonraki değişiklik bir snapshot alır, böylece bu log bir daha okunmaz.

#### `Engine::count_hole(sequence)`
Her kaydın numarası, bir logdan sonrakine geçerken de, öncekinin bir fazlasıdır. `sequence` bundan büyükse aradakiler eksiktir: bir logun son kayıtları, arkalarında sağlam bir şey olmadan bozulabilir ve bunu yalnızca sonraki logun numarası söyler. Bunlar `unread_records_`'a eklenir, `replay`'in önceki logun bozuk yerinin arkasında saydıkları (`unread_before_`) dışında. İçinde kayıt olan son log `torn` diye işaretlenir, hiçbir şey yazmayan bir açılış arada boş bir log bırakır, ve sonraki değişiklik bir snapshot alır, ortasından bozuk bir logda olduğu gibi.

#### `Engine::maybe_snapshot()`
Süren bir snapshot yoksa, depo kapanmadıysa ve `log_since_snapshot_ >= snapshot_after` ise callback'siz bir tane başlatır. Başarısız olandan sonra `kSnapshotRetryAfter` bekler. Her başarılı log sync'inden sonra çağrılır.

#### `Engine::snapshot(loop, callback)`
Depo bozuksa `Io` ile (bellek, diskin kaybettiği değişiklikleri tutuyor olabilir), başka bir snapshot sürüyorsa `Busy` ile reddeder. Aksi halde `start_snapshot`; yanıt çağıranın loop'una post edilir.

#### `Engine::start_snapshot(callback)`
Keeper'a yeni bir `SnapshotTask` post eder.

#### `SnapshotTask` (struct, `kura::detail` içinde)
Belleği keeper'ın loop'unda tek bir dosya olarak yazar, bu sırada geri kalan her şey sürer.

Dosya tek bir anın resmi değildir: gezinti kilidi her seferinde yalnızca birkaç nesne için alır, bu yüzden başlangıcından sonra gelen bazı değişiklikleri içerir, bazılarını kaçırır. Bu sorun değildir, çünkü başlangıçtan beri her şeyin logu kalır ve dosyanın üzerine yapılan bir replay, dosya değişikliklerin hangi kısmını görmüş olursa olsun doğru bellekte biter. Bunu iki kural sağlar. Upload'lar nesnelerden önce gezilir: bu arada tamamlanan bir upload o zaman ikisinden en az biri olarak dosyadadır. Ve dosya, değişikliğini görmüş olabileceği her kayıt diskte olduktan sonra yerini alır.
- `start()`: yere bakar, geçerli log boş değilse yeni bir log açar; böylece her eski log kapsanır.
- `begin()`: son sıra numarasını (`covered`) not eder, her bucket için nesnesiz bir parça yazar, upload'ları encode eder (`next_upload`, birer birer), eski bir `snapshot.tmp`'yi siler ve yenisini oluşturur (`exclusive`, `no_follow`).
- `fill()`: `next_objects` ile adımlar atar, onları kilitsiz encode eder ve `append` ile yaklaşık 1 MiB'lık parçalar yollar.
- `end()`: logun ve segment'lerin nereye kadar yazıldığını not eder, upload'ları, checksum'ı ve en son parça sayısını taşıyan başlığı ekler (ikisinin checksum'ını `crc32c_join` yapar).
- `wait()`: `sync_data` (küçük nesneler şimdiye kadar yalnızca bir logda güvende olabilir), sonra `request_log_sync`.
- `replace()`: dosyayı fsync eder, `snapshot` adına taşır (atomik değişim), kök klasörü fsync eder.
- `drop_logs()`: geçerli olmayan ve `last_sequence <= covered` olan logları siler. `torn` olan bunun yerine `.log.broken` adını alır: eksik olanı arayan kayıtları orada bulur. Depo böyle bir dosyayı asla okumaz ve silmez.
- `write()` disk dolmadan `NoSpace` ile durur, `stopped()` depo kapandığında işi bitirir.
- `finish(result)`: `snapshotting_`'i temizler. Bir hatadan sonra `snapshot.tmp` silinir ve sonraki otomatik snapshot bir dakika bekler.

#### `CompactTask` (struct, `kura::detail` içinde)
Tek bir compaction'ın durumu, çağıranın loop'unda çalışır. Segment'leri birer birer boşaltır: her biri, sonraki yere ihtiyaç duymadan önce kendi yerini geri verir ve bir hata yalnızca kendini geride bırakır. `candidates`'ı (bir segment, `Move`'ları ve kopyalarının baytları), gezintinin `cursor`'ını, `first`'ten `last`'a kadar olan partiyi, yeni kopyaların lease'lerini, son yazılan generation'ı ve `result`'ı tutar.
- `start(live_below)`: kilit altında biri sürüyorsa `Busy`, depo bozuksa `Io`, açılış okunmayan kayıt bulduysa `Corrupt`; aksi halde `choose` ve `compacting_`. Sonra `walk`.
- `choose(live_below)`: kilidi çağıran tutar. Geçerli olmayan, lease'i ve upload ref'i olmayan ve canlı hiçbir şey tutmayan ya da `size * live_below`'dan azını tutan bir segment adaydır. En boş olanlar önce gelir.
- `walk()`: adaylardaki chunk'ları `next_objects` ile bulur, loop'un her dönüşünde bir adım (`next_tick`); böylece loop'taki diğer her şey sürer. Hiçbir aday canlı bir şey tutmuyorsa gerekmez.
- `next_candidate()`: kopyaları diske sığmayan segment'leri atlar (`has_room`).
- `next_batch()`: en çok `kBatchMoves` taşıma ya da `kBatchBytes`, sonra `copy`. Taşıma kalmadıysa `drop`.
- `copy(index)`: chunk baytlarını bir başlık boşluğunun arkasına okur; `seal_chunk` başlığı ve blok checksum'larını yapar ve karşılaştırılacak checksum'ı verir. Okunamayan ya da CRC'si tutmayan bir chunk yerinde bırakılır (`to = from`), bir okuyucu aynı sorunu görür. Aksi halde yer `allocate` eder, yazar, `to`'yu kaydeder, lease'i tutar, `mark_written` çağırır ve devam eder. Bir allocate ya da yazma hatası bütün işi bitirir.
- `point()`: kopyalar hiçbir şey onları göstermeden önce diskte olsun diye `sync_data`, sonra parti için tek bir `Relocate` kaydı.
- `drop()`: kilit altında, kullanan yoksa segment'i siler. Sonra logu bekler: son baytlarını bırakan kayıt hâlâ havada olabilir ve o diske ulaşmadan gelen bir çökme nesneyi geri getirir. Dosya ancak ondan sonra unlink edilir.
- `sync_names()`: data klasörünü fsync eder ve bitirir. Segment'ler atlandıysa ve hiçbiri silinmediyse `NoSpace`.
- `finish(answer)`: `compacting_`'i temizler ve bir kez yanıt verir.

Kaldırılmış bir segment'i zaten tutan bir okuyucu okumaya devam eder, çünkü açık dosyaya bir `shared_ptr` tutar.

#### `Engine::compact(loop, live_below, callback)`
Önce `upload_lifetime`'dan eski upload'ları unutur, parçaları segment'leri tutar. Sonra işi oluşturur ve `start`'ını çağırır.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| `Options::chunk_size` | 1 MiB | Bir chunk'ın boyutu, açık bir yazıcının en fazla belleği |
| `Options::segment_size` | 1 GiB | Tek bir segment dosyasının en büyük boyutu |
| `Options::max_object_size` | 64 GiB | En büyük nesne |
| `Options::snapshot_after` | 64 MiB | Otomatik snapshot'tan önceki ağırlıklı log baytı |
| `Options::kept_changes` | 100000 | Replikalar için tutulan değişiklikler |
| `Options::sync` | true | Yanıttan önce fsync; yalnızca testlerde kapalı |
| `Options::keep_free` | 64 MiB | Yeni nesnelerin diskte boş bıraktığı yer, küçük bir diskte yirmide biri |
| `Options::max_buckets`, `max_uploads` | 10000 | Fazlası `TooMany` verir |
| `Options::upload_lifetime` | 7 gün | Bu kadar süre parça almayan bir upload unutulur |
| `kMaxPartNumber` | 10000 | Bir parçanın en büyük numarası |
| `kMaxPage` | 10000 | Tek bir `list` ya da `changes`'in en çok girdisi |
| `kMaxChangeBytes` | 32 MiB | Tutulan değişikliklerdeki adlar |
| `kStepObjects`, `kStepChunks` | 256, 16384 | Nesnelerin üzerindeki bir gezintinin adımı bu kadarından sonra biter |
| `kSnapshotPiece` | 1 MiB | Snapshot yaklaşık bu boyda parçalarla yazılır |
| `kSnapshotRetryAfter` | 60 sn | Başarısız bir snapshot'tan sonraki bekleme |
| `kBatchMoves`, `kBatchBytes` | 1024, 32 MiB | Tek bir `Relocate` kaydındaki taşımalar |
| `kMostMissing` | 1048576 | Bozuk bir yerin arkasındaki bir kaydın sıra numarasının sonuncudan ne kadar uzak olabileceği |
| `kRecordShare`, `kKeeperShare` | 2, 4 | Yeni bir şeyin kaydı yedek alanın yarısını, snapshot ve compaction dörtte birini boş bırakır |
| `kBlockSize` | 16 KiB | `kInlineLimit`'in üstündeki bir chunk'ın kendi checksum'ı olan parçası |
| `kMaxKeySize` | 1024 | Bayt cinsinden en uzun key |
| `kMaxMetadataSize` | 2048 | İçerik türü artı tüm metadata adları ve değerleri |
| bucket adı | 3 ila 63 karakter | `a-z 0-9 . -`, `.` ya da `-` ile başlamaz ve bitmez |
| `kChunkHeader` | 12 | Her chunk'tan önce Magic (4) + uzunluk (4) + CRC (4) |
| `kChunkMagic` | `0x3148484b` | Bir chunk'ın başlangıç işareti (`chunk.cpp`) |
| `kBlocksMagic` | `0x4248484b` | Bir chunk'ın arkasındaki blok checksum'larının başlangıç işareti (`chunk.cpp`) |
| `kInlineLimit` | 64 KiB | Bu boyuta kadar tek chunk'lı nesneler log kaydının içinde de taşınır |
| `kInlineWeight` | 16 | Inline baytlar snapshot tetikleyicisine bu kadar kat daha az sayılır |
| `kRecordHeader` | 8 | Bir log kaydının uzunluğu ve CRC'si |
| `kRecordPrefix` | 9 | Tür (1) ve sıra numarası (8), CRC ile kapsanır |
| `kSnapshotMagic` | `0x53484b4b` | Bir snapshot dosyasını işaretler |
| `kSnapshotVersion` | 1 | Snapshot düzeninin sürümü |
| `log_tries` | 60 | Çağıranın haberi olmadan önce başarısız bir log yazmasının denenme sayısı |
| `kLogRetryEvery` | 1 saniye | Bu denemeler arasındaki bekleme |
| `kCastagnoli` | `0x82f63b78` | CRC-32C polinomu (reflected) |
| worker loop girdileri | 64 | Deponun kendi thread'lerinin loop boyutu |
| worker timer'ı | 1 saat | Böyle bir loop'u çalışır tutan no-op timer |
| upload id | 32 hex karakter | 16 rastgele bayttan |
| dosyalar | `data/%08x.seg`, `log/%016x.log`, `log/%016x.log.broken`, `snapshot`, `snapshot.tmp` | Depo klasörünün düzeni |

## Dikkat edilecek tuzaklar

- Bir callback'i engine mutex'i altında asla çalıştırma. `commit`, `allocate`, `finish_sync` ve diğerleri ihtiyaçları olanı kopyalar, kilidi açar ve ancak sonra callback'i çağırır. Bu kuralı koru.
- `apply`, canlı commit'ler ve replay tarafından ortak kullanılır. `apply`'daki bir değişiklik eski logların nasıl okunduğunu değiştirir. Kayıt düzenleri ve `RecordType` numaraları diskte durur ve değişmemelidir; bunun yerine sonraki numarayla yeni bir tür ekle.
- Bellek, log yazması bitmeden değiştirilir. Kalıcı bir log yazma hatası (yer yokluğu dışında) `broken_` ayarlar ve o andan itibaren tüm yazmalar, snapshot'lar ve compaction'lar `Io` ile başarısız olur. Yalnızca depoyu yeniden açmak bunu düzeltir.
- Başarısız bir log yazması aynı yerde yeniden denenir ve bu sırada yeni commit'ler reddedilir (`stalled_`). Bu bilerek yapılmıştır, logdaki bir delik, ondan sonraki her şeyi kaybettirirdi.
- Herhangi bir başarısız fsync'ten sonra depo bozuk işaretlenir, çünkü bir sonraki fsync çekirdeğin attığı sayfalar için başarılı olabilir.
- Sync turları motorun kendi thread'inde ve loop'unda çalışır. Bekleyenler kendi loop'larında `run_on` ile yanıtlanır. Motorun son sahibi o thread olabilir, bu yüzden destructor bu durumda detach eder.
- `next_segment_` asla düşmemeli ya da logun hâlâ andığı bir numarayı yeniden kullanmamalıdır. `count_chunks` ve snapshot bunu güvende tutar.
- Compaction, `leases` ya da `upload_refs` olan segment'leri atlar. Parça chunk'ları, upload tamamlanana ya da iptal edilene kadar oldukları yerde kalır.
- `CompleteUpload` bayt kopyalamaz, bu yüzden nesne chunk konumlarını parçalarla paylaşır. Multipart etag, tüm içeriğin SHA-256'sı değildir.
- Bellekteki bir nesne yerinde değiştirilmez, başkaları onu okuyor olabilir. Yenisini yap ve map'e koy, `Relocate`'in yaptığı gibi.
- Bir replay, değişikliği snapshot'ta zaten olan bir kayda rastlayabilir. `apply`'daki yeni bir durum iki kez uygulandığında aynı bellekte bitmelidir.
- Bir snapshot upload'ları nesnelerden önce gezer. Başka bir şeye dönüşen yeni bir durum türü sıra konusunda aynı özeni ister.
- `Decoder` buffer'a bakar (view), kopyalamaz. Decode ederken buffer'ı canlı tut.
- `Sha256::update` ve `finish`, OpenSSL hatalarını yok sayar.
- `file(GLOB_RECURSE ...)` yeni kaynak dosyalar için CMake düzenlemesi gerekmediği anlamına gelir, ama silinen bir dosya için yeniden yapılandırma (reconfigure) gerekir.

## Nasıl değiştirilir

1. Yeni bir log kayıt türü ekle (örneğin bir "nesneyi yeniden adlandır"): `src/engine.hpp` içindeki `RecordType`'a sonraki numarayla (11) bir değer ekle. `engine.cpp` içindeki `Engine::apply`'a bir `case` ekle. Payload'u `Encoder` ile kuran ve bir `check` lambda'sıyla `commit` çağıran genel bir metot yaz (`store.hpp`, `store.cpp`, `engine.hpp` içindeki `Engine`). Replikaların gördüğünü değiştiriyorsa `remember` çağır. Chunk'lara dokunuyorsa `count_chunks`'ı doğru tut. `tests/store_test.cpp` içine bir test ve bir çökme (crash) testi ekle.
2. Yeni bir hata ekle: onu `include/kura/store.hpp` içindeki `enum class Error`'a ve `src/store.cpp` içindeki `describe`'a ekle. `engine.cpp` içinden `fail(...)` ile döndür.
3. Yeni bir seçenek ekle: alanı varsayılanıyla `store.hpp` içindeki `Options`'a ekle, kuralları gerekiyorsa `src/open.cpp` içindeki `Engine::open` doğrulamasında denetle, sonra `engine.cpp` içinde `options_` üzerinden oku.
4. Snapshot düzenini değiştir: `kSnapshotVersion`'ı artır ve `decode_snapshot`'ın eski sürümü okuyabilmesini sağla. `SnapshotTask` ve `decode_snapshot`'ı birlikte düzenle. Eski bir Kura yeni bir sürümü açamaz, geri dönüş için bir plan gerekir.
5. Compaction seçimini değiştir: `CompactTask::choose`'u düzenle (segment filtresi ve `live_below` kuralı). walk, copy, point ve drop adımlarının değişmesi gerekmez.
