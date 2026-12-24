# kura-core — bölüm 2: engine.hpp, io.cpp, open.cpp, store.cpp

## Bu bölüm nedir

Önce kelimeler. **Ansekai** oyun backend'idir. **Tsunagi**, onun altındaki ağ ve disk motorudur ve io_uring üzerine kuruludur (io_uring, Linux'ta çekirdekten bloklamadan G/Ç (I/O) istemenin bir yoludur). Bir **loop** (`tsunagi::Loop`), tek bir thread üzerinde çalışan bir Tsunagi olay döngüsüdür. **Kura** nesne deposudur: tek bir diskte, "bucket" (kova) adlı yerlerin içinde dosyaları ("nesneleri") tutan küçük bir kütüphanedir, biraz S3'e benzer. Ansekai'nin Storage modülü onu kullanır (bkz. `Ansekai/backend/CMakeLists.txt`, `KURA_DIR`).

Bu bölümde dört dosya var. `engine.hpp` motorun özel başlığıdır: içerideki her struct'ı, `Engine` sınıfını ve alanlarını listeler. `io.cpp` akış yazıcısının ve okuyucusunun gövdelerini (`WriterCore`, `ReaderCore`) ve herkese açık `ObjectWriter` ile `ObjectReader` sarmalayıcılarını taşır. `open.cpp`, bir başlatmadan ya da çökmeden sonra bir depo klasörünü belleğe geri okuyan uzun adım zinciri olan `Engine::open`'ı taşır. `store.cpp` herkese açık `Store` sınıfını (her çağrıyı `Engine`'e ileten ince bir ön kapı) ve `describe(Error)` fonksiyonunu taşır.

Büyük mantık (log kayıtları, senkronizasyon turları, sıkıştırma (compaction), snapshot'lar, bucket'lar, yüklemeler) bu modülün 1. bölümü olan `engine.cpp` içinde durur. Burada `Engine` üyelerinin girdileri, başlıktan ve `engine.cpp`'nin gösterdiklerinden yazılmıştır ve bilerek kısa tutulmuştur.

## Baştan sona nasıl çalışır

Diskteki depolama düzeni, `Options::path` altında:

```
<path>/
  data/00000001.seg ...   segments: files full of chunks (8 hex digits)
  log/0000000000000001.log  logs: records of changes (16 hex digits)
  snapshot                 a full copy of memory, replaces old logs
```

Açılış:

```
Store::open
  -> Engine::open (checks Options, strips trailing "/")
     -> OpenTask: make_folders -> open_folders -> list
        -> open_segments (one by one) -> read_snapshot -> read_logs
        -> (each log: replay, then repair rewrites its inline chunks) -> sync_repaired -> start_log
        -> Engine::open_log (new empty log) -> callback(engine)
  -> Store wraps the engine and calls the user callback
```

Bir nesne yazma:

```
Store::put -> Engine::put -> ObjectWriter (holds WriterCore)
  write(bytes)  -> bytes collect in a chunk (12-byte header + data)
                   a full chunk -> flush -> Engine::allocate -> file write -> mark_written
  finish()      -> flush last chunk -> Engine::sync_data (fsync segments)
                   -> Engine::commit_put (log record, fsync log) -> callback(ObjectInfo)
```

Okuma:

```
Store::get -> Engine::get -> ObjectReader (holds ReaderCore)
  read(buffer) -> chunk of the position -> load: the whole chunk, or only the blocks of a small range
                  -> check crc32c -> copy bytes -> next call
```

**Chunk** (parça), diskteki veri birimidir. Düzeni: sihirli bir değer (magic), uzunluk (u32), crc32c (u32), ardından baytlar; 64 KiB'ın üstündeki bir chunk'ta baytların arkasında her 16 KiB blok için bir checksum (bkz. 1. bölümde `chunk.hpp`). **Segment**, chunk'ların sonuna eklendiği büyük bir dosyadır. **Log**, her biri bir değişiklik olan kayıtlardan ("bucket oluştur", "nesne koy"...) oluşan bir dosyadır. **Snapshot**, bellekteki her şeyin periyodik dökümüdür; böylece bir başlatma dev bir log'u baştan oynamak (replay) zorunda kalmaz.

## Dosyalar

### `include/kura/store.hpp` 1. bölümde anlatıldı. Bu bölüm yalnızca onun türlerini kullanır (`Options`, `Error`, `Callback`, `ObjectInfo`...).

### `src/engine.hpp` — özel başlık: tüm iç türler ve `Engine` sınıfı

Her şey `namespace kura::detail` içindedir. Başlığı yalnızca Kura'nın `.cpp` dosyaları include eder, kullanıcılar asla etmez.

#### `failing_syncs` (inline `std::atomic<int>`)
Bir test kancasıdır (hook). Testler, o kadar sayıda fsync'in başarısız olması için bunu ayarlar; sayfalarını kaybetmiş bir diski taklit eder. Depo bunu asla ayarlamaz. Varsayılan 0.

#### `room_of_disk`, `log_tries`, `before_step`
Diğer test kancaları: deponun inandığı boş yer (sıfırın altında: diske sor), bir log kaydının kaç başarısız denemesini çağıranın bekleyeceği (60) ve bir gezintinin her adımından önce, kilit boştayken çalışan bir fonksiyon.

#### `kChunkHeader` (12)
Her chunk verisinden önceki baytlar: magic (4) + uzunluk (4) + crc32c (4). `chunk.hpp` içinde tanımlıdır. `WriterCore` bir chunk'ın başında ona yer bırakır, bir `Location` onun arkasını gösterir.

#### `kInlineLimit` (64 KiB)
Tam olarak bir chunk'ı olan ve bu boyutta ya da daha küçük olan bir nesne, log kaydının içine de kopyalanır ("inline"). Böylece çağırana verilen cevap, önce segment sonra log değil, yalnızca log'un bir fsync'ini bekler.

#### `kInlineWeight` (16)
Inline baytlar `log_since_snapshot_` değerine (ne zaman snapshot alınacağına karar veren sayı) 1/16 oranında sayılır; çünkü replay'in daha çok okumasına yol açarlar ama bellekte yeni bir şey değiştirmezler.

#### `struct Location`
Bir chunk'ın baytlarının nerede olduğu: `segment` (id), `offset` (başlığın ÖTESİNE, yani payload'a işaret eder), `length` (payload baytları), `crc` (payload'ın crc32c değeri). Varsayılan (defaulted) bir `operator==` vardır. Nesneler, parçalar (parts), okuyucular, yazıcılar ve sıkıştırma tarafından kullanılır.

#### `struct Object`
Saklanan tek bir nesne: `ObjectInfo info` ve sırayla `std::vector<Location> chunks`. Bellekte bir `shared_ptr<const Object>`'tir (`ObjectMap`): hiç değişmez, yeni bir sürüm yerini alır; okuyucular, snapshot'lar ve compaction onu bu yüzden kilitsiz kullanır.

#### `struct Part`
Çok parçalı (multipart) yüklemenin bir parçası: `size`, 32 baytlık SHA-256 `hash`, `chunks`.

#### `struct Upload`
Açık bir multipart upload: `bucket`, `key`, `PutOptions options`, `std::map<uint32_t, Part> parts` (parça numarasından parçaya), `bytes` (parçaların tuttuğu) ve `used` (en son ne zaman parça yazıldığı ya da deponun başlangıcı).

#### `struct Cursor`
Bütün nesnelerin üzerindeki bir gezintide bir yer: `next_objects`'in verdiği sonuncunun bucket'ı ve key'i.

#### `struct Segment`
Bir segment dosyası. Alanlar: `id`, `path`, `tsunagi::fs::File file`, `size` (yazıcılara şimdiden verilmiş baytlar), `live` (nesnelerin ve parçaların hâlâ işaret ettiği baytlar), `upload_refs` (parçalara ait chunk'lar; sıkıştırma böyle bir segmente dokunmaz), `leases` (burada yazıp bitirmemiş yazıcılar; chunk'ları henüz canlı sayılmaz). Bu sayıları engine mutex'i korur. Okuyucular bir `shared_ptr<Segment>` tutar; böylece sıkıştırma segmenti haritadan çıkarabilir ve dosya onların altında kapanmaz.

#### `struct Lease`
Bir `shared_ptr<Engine>` ve bir `shared_ptr<Segment>` tutar. Bir lease (kiralama) yaşadığı sürece sıkıştırma o segmentten uzak durur. Yıkıcı `~Lease`, kilit altında `leases` değerini azaltan `Engine::release(segment)` fonksiyonunu çağırır. `Engine::allocate` içinde oluşturulur, yazıcı tarafından saklanır (`WriterCore::leases`) ve commit cevap verdiğinde `WriterCore::finish` içinde temizlenir.

#### `struct LogFile`
Bir log dosyası: `first` (numarası), `path`, `file`, `size` (yazılan ya da ayrılan baytlar), `last_sequence` (içindeki en yüksek sıra numarası), `torn` (bozuk bir kaydın arkasında sağlam kayıtlar var ya da son kayıtları eksik). Bir snapshot `last_sequence` değerini kapsadığında dosya çöp olur; `torn` olan `.log.broken` diye saklanır.

#### `struct LogWrite`
Diske giden bir log kaydı. Dosyayı (şu an yazan loop'un), kayıt metnini, `LogFile`'ı, `file_offset`'i, `start`/`end`'i (genel `log_position_` sayacındaki yer), çağıranın loop'unu, `callback`'ini, `answered`'ı, `tries`'ı ve keeper'ın loop'unun bir `unique_ptr<Timer>`'ını tutar. Başarısız bir yazma (örneğin dolu disk) aynı offset'te yeniden denenir, bkz. `Engine::logged`.

#### `struct Allocation`
`Engine::allocate` fonksiyonunun cevabı: `segment`, `offset` (chunk BAŞLIĞININ offset'i), `lease`.

#### `struct SyncWaiter`
Bir fsync bekleyen tek çağıran: `loop`'u, kalıcı (durable) olmasını `need` ettiği sayı ve `callback`'i.

#### `struct SyncState`
Bir tür senkronizasyonun (veri ya da log) durumu: `durable` (buraya kadar her şey diskte), `running` (bir tur sürüyor), `waiters`. `data_sync_` ve `log_sync_` için kullanılır. Amaç grup commit'tir (group commit): bir yazma yığını tek bir fsync öder.

#### `enum class RecordType : uint8_t`
Log kayıt türleri: `CreateBucket=1`, `DropBucket=2`, `Put=3`, `Delete=4`, `BeginUpload=5`, `PutPart=6`, `AbortUpload=7`, `CompleteUpload=8`, `Relocate=9` (sıkıştırma bir chunk'ı taşıdı), `PutInline=10` (chunk'ını da taşıyan bir put; segment kaybetmişse diye replay chunk'ı yeniden yazar). Bu numaralar diskte durur. Asla yeniden numaralandırılmaz.

#### `struct Repair`
Replay sırasında bir `PutInline` kaydında bulunan chunk: `segment`, `offset` (başlığın), `bytes` (başlık artı veri, okunmakta olan logun içine bir view). `replay` onu `repairs_`'e koyar, `OpenTask::repair` bir sonraki log okunmadan geri yazar.

#### `run_on(target, current, function)`
Burada bildirilir, `engine.cpp` içinde tanımlanır. `target == current` ise fonksiyonu hemen çağırır; değilse onu hedef loop'a `post` eder. Senkronizasyon cevapları çağıranın loop'una bu yolla döner. Durmuş bir loop ile çağırmak thread güvenli değildir.

#### `class Engine : std::enable_shared_from_this<Engine>`
Gerçek depo. Kopyalanamaz. Her herkese açık çağrı, o thread'in loop'uyla her thread'den gelebilir. Bellek durumunu `mutex_` adlı bir mutex korur. Yorumlardaki kural: hiçbir callback kilit altında çalışmaz.

Herkese açık üyeler (her biri bir satır; `open` dışında gövdeler `engine.cpp` içindedir):
- `Engine(Options)`: iki `Worker` thread'i kurar, fsync turları için `syncer_` ve snapshot'lar ve yeniden denenen log kayıtları için `keeper_`. Neden: çağıranların loop'ları durabilir ve böyle bir loop'ta başlatılan bir sync turu diğer loop'ların bekleyenlerini hiç yanıtlamazdı.
- `~Engine()`: üyeler iki thread'i bitirir.
- `close()`: keeper'ı bitirir ve yer bekleyen log kayıtlarından vazgeçer, böylece klasörde kendi kendine hiçbir iş kalmaz. `~Store` çağırır.
- `static open(loop, options, callback)`: `open.cpp` içinde tanımlıdır, aşağıya bakın.
- `options()`: `Options`'ı referansla döndürür.
- `create_bucket`, `drop_bucket`, `buckets()`: bucket yönetimi; ilk ikisi birer log commit'idir.
- `put`, `get`, `head`, `remove`, `list`: nesne işlemleri. `put` ve `get` hemen bir yazıcı ya da okuyucu (veya bir `Error`) döndürür, disk işi sonra onlar aracılığıyla yapılır.
- `begin_upload`, `find_upload`, `uploads`, `put_part`, `complete_upload`, `abort_upload`: multipart upload.
- `changes(after, limit)`: replikalar için değişiklik geçmişi; atıldıysa `Error::TooOld`.
- `compact(loop, live_below, callback)`, `snapshot(loop, callback)`, `stats()`.
- `allocate(loop, bytes, share, callback)`: geçerli segment'te bir chunk'a yer verir ya da yeni bir segment bekler (`room_waiters_`), kimse açmıyorsa bir tane açar. Disk neredeyse doluysa `NoSpace`.
- `mark_written(segment)`: segmenti kirli (dirty) işaretler ve yeni bir "generation" (nesil) numarası döndürür. `sync_data` daha sonra bu generation kalıcı olana kadar bekler.
- `sync_data(loop, generation, callback)`: kirli segmentlerin grup fsync'i. Generation 0 ya da `options.sync == false` ise hemen cevap verir.
- `commit_put`, `commit_part`: bir log kaydı yazarak bir nesneyi ya da parçayı görünür kılar.
- `release(segment)`: yalnızca `Lease` tarafından kullanılır.

Özel (private) üyeler:
- `Check` = `std::function<std::optional<Error>()>`.
- `commit(...)`: tek bir kilit altında denetler, bir sıra numarası alır, belleğe uygular, kaydı çerçeveler; sonra log'a yazar ve log fsync'inden sonra cevap verir. `broken_`, `stalled_ > 0` ya da log yoksa `Error::Io` verir.
- `write_log`, `logged`, `retry_log`: bir kaydı yazar; başarısız olan keeper'ın loop'unda her saniye yeniden denenir. Çağıranı 60 denemeden sonra `NoSpace` alır, yer yoksa denemeler hiç bitmez. Başka türden bir hata aynı süreden sonra `broken_` ayarlar ve depo yeniden açılana kadar değişiklik almaz.
- `apply(type, sequence, payload)`: bir kayıttan belleği değiştirir. Replay aynı fonksiyonu kullanır; böylece canlı durum ile replay edilmiş durum birbirinden ayrılamaz.
- `count_chunks`, `place_object`, `drop_object`, `remember`: canlı bayt hesabı, bir nesneyi map'e koyma ve çıkarma, `changes_` deque'unu tutma (`kept_changes` uzunluğunda; daha eskiler `changes_floor_`'u yükseltir).
- `find_object`, `hold_segments`, `next_objects`: bir nesneyi arama, bir okuyucuya segment'lerini verme ve bütün nesnelerin üzerindeki bir gezintinin bir adımı.
- `has_room`, `old_uploads`, `abort_uploads`: diskteki yedek alan ve kimsenin sürdürmediği upload'lar.
- `request_log_sync`, `run_data_sync`, `run_log_sync`, `finish_sync`: grup fsync mekanizması. Başarısız bir fsync `broken_` ayarlar (başarısız bir fsync'ten sonra, sonraki bir fsync çekirdeğin attığı sayfalar için bile "evet" diyebilir).
- `open_segment`, `open_log`: yeni bir segment ya da log dosyası oluşturur (`exclusive`) ve ismin çökmeden sağ çıkması için klasörü fsync eder.
- `decode_snapshot`, `replay`, `maybe_snapshot`, `start_snapshot`, `on_keeper`: snapshot ve replay. `replay` ilk yırtık ya da checksum'ı bozuk kayıtta durur, arkasındaki sağlamları sayar ve sağlam olup hiçbir deponun yazmadığı bir kayıt için false verir. `count_hole` iki log arasında eksik olanları sayar.
- `friend struct OpenTask; friend struct CompactTask; friend struct SnapshotTask;`

Bilinmesi gereken alanlar: `buckets_` (bucket'tan anahtara, `Object`'e), `uploads_`, `changes_`, `changes_bytes_`, `object_count_`, `object_bytes_`, `sequence_` (son kayıt numarası), `snapshot_sequence_`, `unread_records_` (bir logun bozuk kaydının arkasında ya da iki log arasında eksik), `unread_before_` (bunlardan, önceki logun söyledikleri), `segments_`, `current_`, `opening_segment_`, `room_waiters_`, `next_segment_`, `logs_`, `log_`, `next_log_`, `dirty_logs_`, `log_position_`, `changes_floor_`, `compacting_`, `broken_`, `stalled_`, `log_retries_`, `replaying_`, `repairs_`, `log_since_snapshot_`, `snapshotting_`, `next_snapshot_`, üç klasör dosyası `root_folder_`, `data_folder_`, `log_folder_` (dizin girdilerini fsync etmek için açık tutulur), `syncer_`, `keeper_`, `written_generation_`, `dirty_segments_`, `data_sync_`, `log_writes_` (havadaki yazmalar; log yalnızca ilk boşluğa kadar kalıcıdır), `log_written_`, `log_sync_`.

#### `struct WriterCore : enable_shared_from_this`
Bir `ObjectWriter`'ın arkasındaki durum. Alanlar: `engine`, `loop`, `dropped` (kullanıcı nesnesi yok edildi), `busy` (bir çağrı çalışıyor), `finished`, `bucket`, `key`, `options`, `upload` ve `number` (bu bir parça olduğunda ayarlanır), `file` (yoldaki chunk'ın), `chunk` (doldurulan tampon, önce başlık için yer), `inline_chunk`, `chunks` (şimdiden yazılmış konumlar), `leases`, `hash` (`Sha256`), `size`, `generation`. Metotlar `write`, `finish`, `flush` (bkz. `io.cpp`).

#### `struct ReaderCore : enable_shared_from_this`
Bir `ObjectReader`'ın arkasındaki durum. Alanlar: `loop`, `dropped`, `busy`, `object` (paylaşılan, hiç değişmez), `segments` (aralığınkiler, canlı tutulur), `position`, `end`, `index` ve `start` (konumun chunk'ı ve nesnedeki offset'i), `file` (süren okumanın), `cache` ve `cache_from` (o chunk'ın baytları ve içinde nereden başladıkları). Metotlar `read`, `load`, `load_chunk`, `load_blocks`, `fetch`.

### `src/io.cpp` — akış yazıcısı ve okuyucusu

Anonim namespace yardımcıları artı `WriterCore`, `ReaderCore`, `ObjectWriter`, `ObjectReader`. Çağıranlar: `Store::put`, `Store::put_part`, `Store::put_bytes`, `Store::get` ve bunlar aracılığıyla Ansekai'nin `src/storage/storage.cpp` ve `src/cache/cache.cpp` dosyaları (Kura başlığını include ederler).

#### `fail(Error)` (private)
`std::unexpected(error)` döndürür. Yalnızca kodu kısaltır.

#### `grow(chunk, more, full)` (private)
Bir chunk'ta daha fazla bayt için yer açar. İkiye katlar ve dolu bir chunk'ın belleğini ancak yarısını tuttuğunda alır: birkaç bayt almış ve bekleyen bir yazıcı birkaç bayt tutar.

#### `WriterCore::write(bytes, callback)`
Nesneye bayt ekler. Adımlar:
1. `dropped` ise sessizce döner (hiçbir callback gelmez).
2. `busy` ya da `finished` ise `Error::Busy` ya da `Error::Finished` ile cevap verir. Aynı anda yalnızca bir çağrı olur.
3. Baytlar `max_object_size` değerini aşacaksa `Error::TooLarge` ile cevap verir. (`bytes.size() > max - size` olarak denetlenir; böylece taşma (overflow) olmaz.)
4. Gerekirse chunk'ı oluşturur, sonra döngüye girer: chunk'a sığdığı kadar ekler, SHA-256'yı ve `size` değerini günceller.
5. Bir chunk dolduğunda (payload `chunk_size`'a eşit olduğunda) `busy` ayarlanır, `flush` çağrılır ve başarıda kalanla `write` yeniden çağrılır. Başarısızlıkta `finished` işaretlenir ve hata ile cevap verilir.
6. Her şey sığdıysa başarı ile cevap verir.
Uç durumlar: verdiğiniz baytlar callback'e kadar canlı kalmalıdır (kalanı bir görünüm (view) olarak tutulur). Boş `bytes` hemen başarılı olur. Örnek: `chunk_size` 1 MiB'dir, tek çağrıda 2,5 MiB yazarsınız: iki chunk art arda diske gider, 0,5 MiB `finish` için bellekte kalır.

#### `WriterCore::flush(done)`
Geçerli chunk'ı diske gönderir. Boşsa `done(nullopt)`. Aksi halde chunk'ı dışarı taşır (sonraki baytlar yenisini başlatır) ve `seal_chunk` başlığı doldurup blokların checksum'larını ekler. Sonra `Engine::allocate` bir yer verir; bir `File` nesnesi segment'in fd'sini sahiplenmeden (`false`) sarar ve `allocation->offset`'e yazar. Başarıda: lease'i ekler, bir `Location` ekler (offset artı 12, çünkü Location başlığın arkasını gösterir), `inline_chunk`'ı yalnızca bu ilk chunk ise, en çok `kInlineLimit` ise ve yazıcı bir parça değilse (`upload.empty()`) bu baytlara ayarlar; aksi halde null yapar. Sonra `mark_written` generation'ı saklar. Hatalar: ayırma hatası kendi hatasını geçirir (neredeyse dolu bir diskte `NoSpace`); başarısız bir yazma `Error::Io`, yer yoksa `NoSpace` verir. `dropped` ise callback'ler sessizce durur. Baytlar callback'lerde yaşar, bu yüzden bırakılan bir yazıcı onları kernel'in altından serbest bırakmaz.

#### `WriterCore::finish(callback)`
Nesneyi görünür kılar. `write` ile aynı korumalar (dropped, busy, finished). `busy` ve `finished` hemen ayarlanır (bu yüzden başarısız bir finish yeniden denenemez: `busy` tekrar false olur ama `finished` true kalır). Son chunk'ı flush eder, sonra bir inline chunk varsa (log kaydı baytları taşır) generation 0 ile, yoksa son generation ile `Engine::sync_data` çağırır. Sonra SHA-256'yı bitirir. Bir parça için bir `Part` oluşturur ve `commit_part` çağırır. Bir nesne için `Object` alanlarını doldurur (bucket, key, size, etag = SHA-256'nın hex hali, content type, metadata, `system_clock`'tan `created_ms`, chunks) ve inline chunk ile `commit_put` çağırır. `answer` lambda'sı `busy` değerini temizler, lease'leri bırakır (böylece segmentler artık sıkıştırılabilir) ve `dropped` değilse callback'i çağırır. Sıra önemlidir: chunk'lar, kendilerine işaret eden kayıttan önce diske ulaşır.

#### `ReaderCore::read(buffer, callback)`
`buffer`'ı `position`'dan baytlarla doldurur. Korumalar: dropped, busy. `position >= end` ise ya da buffer boşsa 0 yanıtlar (verinin sonu). Yalnızca ileri gider: `index` ve `start` konumun chunk'ına ilerler. Konumdaki bayt cache'te varsa `min(buffer, cache'in kalanı, aralığın kalanı)` kadar kopyalar ve sayıyı yanıtlar. Aralığın artık baytına ihtiyaç duymadığı bir chunk cache'ten hemen çıkar; yavaş bir karşı tarafı bekleyen bir okuyucu hiçbir şey tutmaz. Aksi halde `load` cache'i doldurur ve `read` yeniden çalışır. Tek bir çağrı buffer'dan az bayt döndürebilir: 0 gelene kadar yeniden çağır. Aralık okumaları çalışır, çünkü `Engine::get` `position` ve `end`'i ayarlamıştır.

#### `ReaderCore::load(done)`, `load_chunk`, `load_blocks`
Ne okunacağına karar verir. Bir chunk'ın yarısından fazlasına ihtiyaç duyan bir aralık ya da blok checksum'ı olmayan bir chunk, tamamını tek checksum'ı altında okur (`load_chunk`). Küçük bir kısım önce chunk'ın arkasındaki blok checksum'larını, sonra yalnızca dokunduğu 16 KiB'lık blokları okur (`load_blocks`); böylece 1 baytlık bir aralık 1 MiB'lık bir chunk'a değil tek bir bloğa mal olur. Blok checksum'ları yoksa (chunk'ı eski bir sürüm yazdıysa) ya da bozuksa bütün chunk'a döner. Eşleşmeyen bir checksum `Error::Corrupt` verir.

#### `ReaderCore::fetch(from, size, done)`
Geçerli chunk'ın ya da arkasının baytlarını segment'inden okur. Segment onlardan önce bitiyorsa null, okuma başarısızsa `Error::Io`, bırakılmış bir okuyucu için sessizlik.

#### `ObjectWriter` kurucusu, taşıma kurucusu, taşıma ataması, yıkıcısı
Kurucu bir core alır. Taşıma kurucusu varsayılandır (defaulted). Taşıma ataması önce eski core'unu `dropped` işaretler, sonra yenisini alır. Yıkıcı core'u `dropped` işaretler. Etkisi: bir yazıcıyı bırakmak her şeyi durdurur; baytları sıkıştırma için çöp olur. Log'a hiçbir şey yazılmaz, yani nesne asla görünmez.

#### `ObjectWriter::write`, `ObjectWriter::finish`
Core'a iletir. Taşınmış (moved-from) bir yazıcıda çağırmak çöker (null `core_`) (belirsiz: kodda denetim yok).

#### `ObjectReader` kurucusu, taşıma kurucusu, taşıma ataması, yıkıcısı
Yazıcıyla aynı desen.

#### `ObjectReader::info`, `remaining`, `read`
`info()` nesne bilgisini döndürür. `remaining()` `end - position` değeridir. `read` core'a iletir.

### `src/open.cpp` — bir depo klasörünü açma

#### `file_number(name, digits, ending, number)` (private şablon)
Bir dosya adının tam olarak `digits` kadar hex rakam artı `ending` olduğunu denetler ve numarayı `from_chars` ile 16'lık tabanda ayrıştırır. Klasördeki başka her şey (birinin başıboş dosyası) yok sayılır. `*.seg` (8 rakam) ve `*.log` (16 rakam) için kullanılır.

#### `list_files(folder, digits, ending, files)` (private şablon)
Bir klasörde adını deponun verdiği dosyaları numaraya göre sıralı toplar. Böyle bir adı olan klasörler ve symlink'ler aralarında değildir. Klasör okunamazsa false.

#### `size_of(file)` (private)
Açık bir dosyanın `fstat` ile boyutu, normal bir dosya değilse boş.

#### `struct OpenTask`
`kura::detail` içinde yaşar. Açma, tek bir loop üzerinde asenkron adımlardan oluşan bir zincirdir; bu struct adımların paylaştıklarını tutar: `loop`, `engine`, `callback`, `segments` (id, path), `logs` (number, path), `has_snapshot`, `repaired` (yeniden yazılan segmentlerin id'leri). Her adım bir sonrakini kendi callback'inden çağırır. `Engine`'in friend'idir, bu yüzden özel alanlara dokunur; engine durumunu değiştiren adımlar `mutex_` alır.

- `fail(error)`: callback'i dışarı taşır ve hata ile cevap verir. Bir fail'den sonra zincir durur.
- `make_folders(paths)`: her dizini sırayla oluşturur (`root`, `root/data`, `root/log`). "Zaten var" sorun değildir; diğer hatalar `Error::Io` verir. Sonra `open_folders`.
- `open_folders()`: root, data ve log klasörlerini (dizin fd'si olarak) açar ve engine içinde tutar; fd'leri daha sonra yeni dosya adlarını fsync etmek için kullanılır.
- `open_folder(path, keep, next)`: tek bir dizini açar; `keep` onu engine içinde saklar; sonra `next`. Hata `Error::Io` verir.
- `list()`: düz, engelleyen bir çağrı (ring bir klasörü listeleyemez). `list_files` segment'leri ve logları toplar. `snapshot`'a bakar: orada normal bir dosya olmayan bir şey `Error::Corrupt`'tur, depo onsuz boş görünürdü. Kalmış bir `snapshot.tmp`'yi (hiç yeniden adlandırılmamış, yarım yazılmış bir snapshot) siler, sonra `open_segments(0)`'a gider. Listeleme hata verdiyse `Error::Io`.
- `open_segments(index)`: her segment için okuma+yazma açar (`no_follow`), dosya boyutuyla bir `Segment` kurar, `segments_`'e ekler, `next_segment_`'i id'sinin ötesine yükseltir. Segment'ler kayıtlardan ÖNCE açılır, çünkü kayıtlar onlardaki canlı baytları sayar. Sonunda `read_snapshot`.
- `read_snapshot()`: snapshot yoksa `read_logs(0)`'a gider. Varsa tüm dosyayı okur ve kilit altında `Engine::decode_snapshot` çağırır. Başarısız olursa: `Error::Corrupt` (bir snapshot ancak diske yazıldıktan sonra yerine yeniden adlandırılır, yani bozuk olması bozuk bir disk demektir).
- `read_logs(index)`: her log için sırayla tamamını okur, bir `LogFile` kurar, sonra kilit altında `Engine::replay` çağırır, `logs_`'a ekler, `next_log_`'u yükseltir. Hiçbir deponun yazmadığı bir kaydı olan log, açmayı `Error::Corrupt` ile durdurur. Sonra bu log için `repair`; böylece bellekte aynı anda yalnızca bir log durur. Replay yırtık bir kayıtta durur ama dosyaya bir daha yazılmaz; yeni kayıtlar yeni bir loga gider.
- `repair(index, log_index)`: bu logun replay'inin bulduğu her `Repair` için chunk baytlarını yerlerine yeniden yazar (inline bir chunk bir elektrik kesintisinden sonra segment'te eksik olabilir). Segment artık yoksa (compaction kaldırdıysa) onarım atlanır; daha sonraki bir kayıt nesneyi kopyasına yönlendirir. Yazma segment'in `size`'ını aşarsa onu büyütür ve segment'i `repaired`'da hatırlar. Aynı baytları yeniden yazmak zararsızdır. Sonra bir sonraki log.
- `sync_repaired()`: onarılan her segment'i birer birer fsync eder. Sonra `start_log`.
- `start_log()`: `changes_floor_` değerini en az `snapshot_sequence_` kadar yükseltir (snapshot'tan önceki değişiklikler bilinmez), taze bir log oluşturmak için `Engine::open_log` çağırır ve kullanıcı callback'ine engine ile cevap verir. Hata: `Error::Io`.
- `read_whole(path, next)`: bir dosyayı açar (`no_follow`), tamamını bir string'e okur ve ikisini de verir; kısa bir okuma `Error::Io`'dur.

#### `Engine::open(loop, options, callback)` (static)
Doğrular: `path` boş olmamalı, `chunk_size` sıfır olmamalı ve en çok 1 GiB olmalı ve `segment_size >= chunk_size + kChunkHeader` olmalı (bir chunk segmente sığmalı); aksi halde `Error::InvalidName`. Sondaki eğik çizgileri kırpar (tek başına "/" kalır). `OpenTask`'ı ve `Engine`'i (iki thread'ini başlatır) oluşturur ve `make_folders`'ı başlatır. Yalnızca `Store::open` tarafından çağrılır. Not: `open_log` her zaman YENİ bir log oluşturur ve `current_` segmenti ilk `allocate` sırasında tembel (lazy) oluşturulur.

### `src/store.cpp` — herkese açık `Store` sınıfı

Her metot `string_view` değerini `std::string`'e çevirir ve aynı adlı `Engine` metoduna iletir. `put_bytes` ve `open` dışında kendi mantığı yoktur.

#### `kura::describe(Error)`
Kısa bir metin döndürür: "not found", "bucket not found", "bucket exists", "bucket not empty", "invalid name", "invalid range", "too large", "upload not found", "invalid part", "too old", "corrupt", "io", "finished", "busy", "no space", "too many"; diğer her değer için "unknown". Log'lar içindir.

#### `Store::Store(engine)` ve `Store::~Store()`
Private constructor motoru tutar; destructor `Engine::close` çağırır, süren bir snapshot durur ve callback'i gelmez. Motorun kendisi, onu hâlâ tutan son yazıcı bitince gider.

#### `Store::open`
`Engine::open` çağırır; hatada onu iletir; başarıda `Store`'u `new Store(...)` ile kurar (kurucu özel olduğundan `make_shared` kullanılamaz) ve callback'i çağırır.

#### `Store::create_bucket`, `drop_bucket`, `buckets`
İletir. İsim kuralları (3-63 küçük harf, rakam, nokta, tire) `engine.cpp` içinde denetlenir (`valid_bucket`).

#### `Store::put`
İletir; bir yazıcı ya da hata (`InvalidName`, `BucketNotFound`) döndürür.

#### `Store::put_bytes(loop, bucket, key, bytes, options, callback)`
Zaten bellekte olan veri için kolaylık fonksiyonu. `put` çağırır, yazıcıyı ve baytları callback'lerde yaşasınlar diye `shared_ptr` içine sarar, bir kez `write` sonra `finish` çağırır, ardından `ObjectInfo`'yu ya da ilk hatayı verir. Örnek: `store.put_bytes(loop, "avatars", "u1.png", png, {}, cb)`.

#### `Store::get`, `head`, `remove`, `list`
İletir. `get`, `head` ve `list` `const`'tır ve hemen cevap verir (yalnızca bellek); `remove` bir log commit'idir.

#### `Store::begin_upload`, `put_part`, `complete_upload`, `abort_upload`
İletir (multipart upload), `find_upload` ve `uploads` de öyle. `upload` argümanı `begin_upload`'un verdiği id string'idir.

#### `Store::changes`, `compact`, `snapshot`, `stats`
İletir.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| `kChunkHeader` | 12 | her chunk'tan önce magic + uzunluk + crc32c |
| `kChunkMagic` | 0x3148484b | bir chunk başlığını işaretler (chunk.cpp) |
| `kBlockSize` | 16 KiB | `kInlineLimit`'in üstündeki bir chunk'ın kendi checksum'ı olan parçası |
| `kInlineLimit` | 64 KiB | log kaydında taşınabilen en büyük tek chunk'lı nesne |
| `kInlineWeight` | 16 | inline baytlar snapshot tetikleyicisine 1/16 sayılır |
| `Options::chunk_size` | varsayılan 1 MiB | bir chunk'ın boyutu, açık bir yazıcının en fazla belleği |
| `Options::segment_size` | varsayılan 1 GiB | bir segment dosyasının en büyük boyutu |
| `Options::max_object_size` | varsayılan 64 GiB | bunun üstünde yazıcı `TooLarge` verir |
| `Options::snapshot_after` | varsayılan 64 MiB | snapshot'tan önceki log baytları |
| `Options::kept_changes` | varsayılan 100000 | replikalar için tutulan geçmiş |
| `Options::sync` | true | yalnızca testler kapatır |
| `log_tries` (engine.hpp) | 60 | çağıranın haberi olmadan önce bir log yazmasının başarısız denemeleri |
| `kLogRetryEvery` (engine.cpp) | 1 sn | denemeler arası bekleme |
| segment dosya adı | 8 hex rakam + `.seg` | `data/` içinde |
| log dosya adı | 16 hex rakam + `.log` | `log/` içinde |
| worker loop girdileri | 64 | deponun kendi thread'lerinin loop'larının ring boyutu |

## Isıran şeyler

- Yazıcılar, okuyucular: aynı anda tek çağrı. Biri sürerken ikinci bir çağrı `Error::Busy` verir. `finish`'ten sonra her çağrı `Error::Finished` verir.
- Bir yazıcıyı ya da okuyucuyu bırakmak `dropped` ayarlar; hiçbir callback gelmez. Birini beklemeyin. `write`'a verilen baytları ve `read`'e verilen tamponları callback'e kadar canlı tutun.
- Bir yazıcı ve bir okuyucu, oluşturuldukları loop'a aittir; yalnızca o loop'un thread'inde kullanın.
- İlk başarısız chunk yazmasından sonra yazıcı `finished` olur; yenisini başlatın.
- Finish'teki sıra: önce chunk'lar fsync edilir, sonra log kaydı. Inline nesneler baytları kayıtta taşıyarak ilk adımı atlar.
- Log yazma hatası: her saniye yeniden denenir. 60 denemeden sonra çağıran `NoSpace` alır; yer yoksa denemeler sürer ve yer açılınca depo yeniden çalışır. Başka türden bir hata `broken_` ayarlar ve yeniden açılana kadar her sonraki commit `Error::Io` verir. Başarısız bir fsync de `broken_` ayarlar.
- `RecordType` numaraları ve chunk magic değeri diskteki formatlardır. Bunları değiştirmek eski depoları bozar.
- Eski log dosyalarına bir daha asla yazılmaz; yırtık bir kuyruk kalır ve replay her seferinde orada durur. Sonraki açılış yine de çalışır, çünkü yeni kayıtlar yeni bir log'a gider.
- Okunmayan kayıt bulan bir açılıştan sonra depo çalışmaya devam eder, ama yeniden açılana kadar compact yapmaz. Açılıştan sonra `stats().unread_records`'a bakın ve birine söyleyin. Bir `.log.broken` dosyası, bir insan kaldırana kadar durur.
- Açma işlemi, snapshot ve log'lar okunmadan ÖNCE segmentlerin açılmasını ister (canlı baytları sayarlar).
- `Engine` iki thread başlatır. Son sahip onlardan birinin üzerindeki bir fonksiyon olabilir, `~Worker`'daki detach durumu bunun içindir.
- Bir loop, callback'leri gelene kadar yaşamalıdır: fsync'ler ve snapshot'lar onu deponun thread'lerinden yanıtlar.
- `Store`, `make_shared` ile oluşturulamaz (özel kurucu).
- Çözülemeyen (decode edilemeyen) bir snapshot, açmayı `Corrupt` ile durdurur; atlanmaz.
- `put_bytes` baytları taşır (move); çağrıdan sonra kullanmayın.
- Taşınmış bir `ObjectWriter` ya da `ObjectReader`'ın core'u null'dır (belirsiz: korunmuyor).

## Nasıl değiştirilir

1. **Yeni bir herkese açık Store fonksiyonu ekleme.** `include/kura/store.hpp` içinde (`Store` sınıfı) bildirin, gerçek mantığı `Engine` içinde yazın (`src/engine.hpp` içinde bildirin, gövdesi `src/engine.cpp` içinde), sonra `src/store.cpp` içine aynı desenle tek satırlık bir ileticisi ekleyin (`string_view` değerini `string`'e çevirin, callback'i `std::move` edin). Veriyi değiştiriyorsa `Engine::commit` üzerinden geçin.
2. **Yeni bir hata ekleme.** `store.hpp` içindeki `enum class Error`'ın SONUNA bir değer ekleyin ve `src/store.cpp` içindeki `kura::describe` fonksiyonuna bir case ekleyin (yoksa "unknown" yazdırır).
3. **Yeni bir log kayıt türü ekleme.** `engine.hpp` içindeki `RecordType`'a YENİ bir numarayla bir değer ekleyin (asla yeniden kullanmayın), `engine.cpp` içindeki `Engine::apply` fonksiyonunda işleyin (replay bunu kullanır) ve yalnızca durum gerektiriyorsa snapshot kodlamasına ekleyin. Eski depolar yine açılabilmelidir.
4. **Chunk boyutu kurallarını değiştirme.** `Options` varsayılanları `store.hpp` içindedir; `Engine::open` içindeki (`open.cpp`) denetimler yine geçerli olmalıdır: `segment_size >= chunk_size + kChunkHeader`.
5. **Açmaya yeni bir adım ekleme.** `open.cpp` içindeki `OpenTask`'a bir metot ekleyin ve ondan önceki adımdan çağırın (örneğin `start_log` ya da `sync_repaired` içinden). Hatalarda `fail(...)` çağırın ve engine durumuna dokunurken `engine->mutex_` alın.
