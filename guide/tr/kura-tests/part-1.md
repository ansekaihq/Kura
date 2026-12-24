# kura-tests — bölüm 1: testler, elektrik kesintisi dosya sistemi ve benchmark

## Bu bölüm nedir

Kura, Ansekai'nin nesne deposudur (object store) (Ansekai, oyun backend platformudur). Nesneleri (bir anahtar, bir miktar bayt, bir içerik türü ve metadata) kovaların (bucket) içinde tutar (kova, nesnelerin adlandırılmış grubudur, en üst seviyedeki klasörler gibi). Tsunagi üzerine kuruludur; Tsunagi io_uring tabanlı ağ ve dosya motorudur. Bir Tsunagi `Loop` tek bir olay döngüsüdür (event loop): dönen ve callback'leri çalıştıran tek bir thread. Diske dokunan her Kura çağrısı, bir `Loop` üzerinden callback ile cevap verir.

Bu bölüm, Kura'yı denetleyen ve ölçen her şeyi kapsar:

- `Kura/tests/`: yedi test programı (`checksum_test`, `store_test`, `walk_test`, `record_test`, `crash_test`, `disk_full_test`, `power_test`), küçük bir ortak test araç takımı (`support.hpp` / `support.cpp`), bunları derleyen CMake dosyası ve elektrik kesintisini taklit edebilen sahte bir dosya sistemi (`powercut/powercut_fs.cpp`).
- `Kura/benchmarks/store_bench.cpp`: bir deponun gerçek diskte ne kadar hızlı olduğunu ölçen program. Kendiliğinden hiçbir şey onu çalıştırmaz.

Test çerçevesi (framework) yoktur (GoogleTest yok). Proje kendi çok küçük çerçevesini yazar: `KURA_TEST(name)` makrosu bir fonksiyonu kaydeder, `KURA_CHECK(cond)` makrosu koşul yanlışsa süreci durdurur (abort), `support.cpp` içindeki `main` kayıtlı bütün testleri sırayla çalıştırır. Bir kaynak dosya, bir çalıştırılabilir dosya, bir CTest testidir.

## Baştan sona nasıl çalışır

Derleme: kök `Kura/CMakeLists.txt`, `tests/` klasörünü ve `store_bench` hedefini yalnızca Kura en üst seviye proje olduğunda ekler (`PROJECT_IS_TOP_LEVEL`). `tests/CMakeLists.txt` her test için `kura_add_test(name source)` fonksiyonunu çağırır. `power_test` ve `powercut_fs` yardımcısı yalnızca pkg-config ile `fuse3` bulunursa derlenir.

Tek bir test dosyasını çalıştırmak:

```
main()  (support.cpp)
  |-- optional: KURA_WATCHDOG=n  ->  alarm(n)  (kills a hang with SIGALRM)
  |-- for each registered test (registered at static-init time by KURA_TEST)
  |       print its name to stderr, call it
  |-- print "N tests passed", return 0
```

Tipik bir test (`store_test.cpp`):

```
TempFolder (mkdtemp in /tmp)  ->  Loop  ->  open_store()  ->  calls wrapped with wait<>()
   wait<>() starts a callback call, then drive() turns the loop until the callback sets a flag
```

Üç "zor" test, cevabı verilmiş yazmaların sert ölümlerden sağ çıktığını kanıtlar:

```
crash_test:   parent forks child -> child writes randomly, logs intent/answer lines to a pipe
              parent sleeps, SIGKILLs child, reads the pipe, reopens the store, checks every key

power_test:   parent starts powercut_fs (FUSE) on a mount point
              child (forked) uses a store inside the mount, logs to a pipe
              parent SIGKILLs the child, then unmounts the fake disk = power cut
              the fake disk writes to a state folder only what was fsynced (plus random parts)
              parent reopens the store from the state folder and checks every key
```

Pipe günlüğünde üç satır türü vardır: `I key version` (niyet: çağrı başlamak üzere), `P key version` (bir put cevaplandı), `D key 0` (bir delete cevaplandı). `power_test` içinde flood çocuğu ayrıca `F key version` yazar (başarısız olan bir put). Niyet satırı önce yazılır, çünkü depo yazmayı bitirip cevap satırı gönderilmeden ölebilir. Bu yüzden cevabı olmayan son niyet "emin değil" (unsure) durumundadır: o anahtar eski durumda da yeni durumda da olabilir, ikisine de izin verilir.

## Dosyalar

### `Kura/tests/CMakeLists.txt` — her testi ve isteğe bağlı FUSE testini derler

Kısa bir derleme dosyası. `Threads` paketini bulur, tek bir yardımcı fonksiyon tanımlar ve testleri kaydeder.

#### `kura_add_test(name source)` (CMake fonksiyonu)
`source` ile `support.cpp` dosyasından tek bir çalıştırılabilir dosya üretir, onu `kura` ve `Threads::Threads` ile bağlar, testler klasörü ve `../src` için include dizinleri ekler (böylece testler `checksum.hpp` ve `engine.hpp` gibi özel başlıkları include edebilir), `-Wall -Wextra` açar ve `add_test` ile kaydeder. Her testin `TIMEOUT` değeri 300 saniyedir. `checksum_test`, `store_test`, `walk_test`, `record_test`, `crash_test`, `disk_full_test` için ve (yalnızca FUSE varsa) `power_test` için çağrılır.

#### FUSE bloğu
`find_package(PkgConfig)` ardından `pkg_check_modules(FUSE3 ...)`. `fuse3` varsa `powercut_fs` çalıştırılabilir dosyasını derler (C++23, `PkgConfig::FUSE3` ile bağlar), sonra `power_test` dosyasını derler, ona `KURA_POWERCUT_FS` derleme tanımını verir (`powercut_fs` ikilisinin tam yolu, bir generator expression ile) ve `power_test`'i `powercut_fs`'e bağımlı yapar. fuse3 yoksa power testi sessizce derlenmez. Neden FUSE: root gerektirmeden, senkronlanmamış veriyi unutabilen bir dosya sistemi verir.

### `Kura/tests/support.hpp` — küçük test araç takımı (bildirimler ve şablonlar)

Her test tarafından include edilir. `kura/kura.hpp` dosyasını, Tsunagi `Loop` ve `Timer` sınıflarını içeri alır.

#### `KURA_CHECK(condition)` (makro)
Koşul yanlışsa `file:line: check failed: <text>` yazısını stderr'e basar ve `std::abort()` çağırır. `assert` yerine makrodur; böylece release derlemelerinde de çalışır. Yan etki: ilk başarısız kontrolde bütün test ikilisi ölür, yani bir hata o ikilideki sonraki bütün testleri durdurur. Kontroller callback'ler ve zamanlayıcılar (timer) içinde de çalışır (örneğin `disk_full_test` içinde).

#### `KURA_TEST(name)` (makro)
`name` adında statik bir fonksiyon bildirir, `name_registration` adında statik bir `Registration` nesnesi bildirir (yapıcısı fonksiyonu listeye ekler) ve fonksiyon gövdesini başlatır. Yani `KURA_TEST(my_test) { ... }` yazılır. Testler dosyadaki tanım sırasıyla çalışır (tek bir translation unit içinde statik başlatma sırası kaynak sırasıdır).

#### `namespace kura::test`
- `TestFunction`: `void (*)()`; test, argümansız bir fonksiyondur.
- `class Registration`: yapıcısı `Registration(const char *name, TestFunction function)` yalnızca `support.cpp` içinde tutulan listeye ekler.
- `class TempFolder`: testin sonunda silinen bir klasör (RAII). Yapıcı bir temel yol alır, varsayılanı `"/tmp"`. Yorum nedenini açıklar: `/tmp` çoğu zaman bellektir ve orada fsync hiçbir şeye mal olmaz, bu yüzden gerçek disk isteyen testler başka bir temel yol verir. `path()` klasör yolunu döndürür. Kopyalamaya karşı güvenli değil: kopyalamak klasörü iki kez silerdi (belirsiz: hiçbir kopya kuralı bildirilmemiş; bu bölümde kimse kopyalamıyor).
- `drive(loop, done)`: bool bayrak true olana kadar döngüyü çevirir. Bayrağı başka bir döngü (başka bir thread) de ayarlayabilir.
- `wait<Value>(loop, call)` (şablon): `call` fonksiyonunu çalıştırır, ona cevabı bir `optional<expected<Value, Error>>` içinde saklayan ve bir bayrak ayarlayan bir callback verir; sonra bayrak ayarlanana kadar döngüyü `drive` eder; cevabı döndürür. `Value` `void` da olabilir (o zaman callback türü `DoneCallback` olur, testlerin yazdığı gibi). Testlerde callback'li kodu düz, sıralı koda çeviren budur. Callback hiç çağrılmazsa `wait` hiç dönmez (`KURA_WATCHDOG` bunun içindir).
- `open_store(loop, options)`: bir depo açar, `shared_ptr<Store>` döndürür, açma başarısız olursa testi durdurur.
- `put(loop, store, bucket, key, bytes, options)`: bütün bir nesneyi yazar ve bekler; hatada abort eder; `ObjectInfo` döndürür.
- `put_part(loop, store, upload, number, bytes)`: bütün bir parçayı yazar ve bekler; bilgisini ya da ilk hatayı döndürür.
- `read(loop, store, bucket, key, range, piece)`: bir nesneyi (veya bir `Range` kadarını) `piece` baytlık parçalarla (varsayılan 4096) okur ve bütün baytları ya da ilk başarısız adımın (`get` veya bir `read`) `Error` değerini döndürür.
- `pattern(size, seed)`: belirlenimci sözde rastgele baytlar, her seed için farklı.
- `run_lanes(options, out, first_version, seed)`: lane testlerinde öldürülen süreç, aşağıya bak.
- `class LaneBook`: ebeveynin bütün öldürmeler boyunca lane'ler hakkında bildiği. `read(in)` bir pipe'ın satırlarını alır, `check(loop, store)` bir depoyu onlarla karşılaştırır.

### `Kura/tests/support.cpp` — her test ikilisinin gerçekleştirimi ve `main` fonksiyonu

#### anonim `tests()`
Fonksiyon içi statik bir `vector<pair<const char*, TestFunction>>` döndürür. Statik `Registration` nesneleri oluşturulurken liste var olsun diye fonksiyon içi statik kullanılır (statik başlatma sırası sorununu önler).

#### `Registration::Registration`
Adı ve fonksiyonu `tests()` listesine ekler.

#### `TempFolder::TempFolder(base)`
`<base>/kura_XXXXXX` desenini kurar, `mkdtemp` çağırır, başarılı olduğunu kontrol eder, yolu saklar.

#### `TempFolder::~TempFolder`
`std::filesystem::remove_all(path_)`. İçindeki depo dahil her şeyi siler.

#### `TempFolder::path`
Saklanan yolu döndürür.

#### `drive`
Her 1 ms'de boş bir callback ile tetiklenen bir `Timer` oluşturur, sonra `done` olana kadar `loop.wait()` döngüsünü çalıştırır. Zamanlayıcının nedeni: bir post (bir döngüye başka bir döngüden/thread'den gönderilen mesaj) tek başına döngüyü uyanık tutmaz; bekleyen bir zamanlayıcı olmazsa `loop.wait()` sonsuza kadar uyuyabilir. Aynı hile `store_bench.cpp` içine de kopyalanmıştır. Sınır durumu: `done` bir `const bool &` üzerinden okunur, yani başka bir thread ayarlar; atomik değildir (belirsiz: görünürlük için döngü uyanışlarına güvenir; pratikte testler onu yalnızca aynı döngüden ayarlar).

#### `open_store`
`Store::open(loop, options, callback)` çağrısını `wait` üzerinden yapar, sonucu `KURA_CHECK` ile kontrol eder.

#### `put`
`store.put_bytes(...)` çağrısını `wait` üzerinden yapar, kontrol eder, bilgiyi döndürür.

#### `read`
`store.get` ile bir okuyucu (reader) açar. Başarısız olursa `unexpected(error)` döndürür. Sonra bir okuma 0 bayt döndürene kadar tekrarlar: `wait` üzerinden `reader->read(buffer, callback)`, her parçayı ekleyerek. Baytları döndürür.

#### `pattern`
xorshift64 üreteci: durum `seed * 0x9e3779b97f4a7c15 + 1` ile başlar, sonra her bayt için `state ^= state << 13; ^= >> 7; ^= << 17` yapar ve en düşük baytı alır. Aynı seed ve boyut her zaman aynı baytları verir; böylece bir test beklenen baytları saklamadan yeniden kurabilir.

#### `put_part`
`wait` üzerinden `store.put_part`, `write` ve `finish`.

#### `run_lanes` ve `Lane` sınıfı
Tek bir loop üzerinde 12 lane, her birinin kendi 6 anahtarı vardır. Bir lane çağrıları art arda yapar: bir put (küçük ya da 150 KB'a kadar), bir silme ya da ilk parçası iki kez gönderilen iki parçalı bir upload. Yani her an havada 12 çağrı vardır. Bir snapshot, sonuncusu biter bitmez başlar, bir compaction her 5 ms'de bir. Her lane bir çağrıdan önce `I key version`, sonra `P` (yanıtlandı) ya da `N` (reddedildi) yazar.

#### `LaneBook::read`, `LaneBook::check`
`read` her anahtarın son yanıtlanan sürümünü ve yanıtsız çağrıları tutar. `check` her anahtarın kendi sürümünü ya da yanıtsız çağrının bırakacağını tutmasını ve bucket'ta başka bir şey olmamasını ister.

#### `main`
`KURA_WATCHDOG` ortam değişkeni ayarlıysa `alarm(seconds)` çağırır: alarm çaldığında süreç SIGALRM ile ölür, böylece takılma orada durur ve bir hata ayıklayıcı nerede beklediğini gösterir. Sonra her testi çalıştırır, adını stderr'e basar ve en sonda `<n> tests passed` yazar. 0 döndürür. (Başarısızlıklar return'e hiç ulaşmaz: abort eder.)

### `Kura/tests/checksum_test.cpp` — CRC32C ve SHA-256 testleri

Özel `checksum.hpp` dosyasını include eder (`../src` include yolu bunu mümkün kılar). `kura::detail::crc32c`, `Sha256` ve `to_hex` kullanır. CRC32C her chunk'ın sağlama toplamıdır (checksum); SHA-256 nesnenin etag değeridir.

#### anonim `sha(bytes, piece)`
`bytes` verisini `piece` baytlık parçalarla (varsayılan `SIZE_MAX` = hepsi bir seferde) `Sha256::update` ile hash'ler, sonra `finish()` çağırır ve `to_hex` ile küçük harfli hex döndürür.

#### `KURA_TEST(crc32c_matches_the_standard)`
- `crc32c("123456789") == 0xe3069283` (standart doğrulama değeri) ve `crc32c("") == 0`.
- Zincirleme: 500. baytta ikiye bölünen 10007 baytlık bir desen için `crc32c(second_part, crc32c(first_part))` değeri `crc32c(whole)` değerine eşittir. Yani `crc32c` fonksiyonunun ikinci argümanı o ana kadarki çalışan değerdir.
- Tek bir bitin çevrilmesi (777. bayt) sağlama toplamını değiştirir.

#### `KURA_TEST(checksums_of_two_pieces_join)`
`crc32c_join` her bölünme için bütünün checksum'ını verir, `CrcJoiner` aynısını tek boyda 200 parça için.

#### `KURA_TEST(a_sealed_chunk_has_the_checksum_of_its_bytes)`
Sınırların etrafındaki uzunluklar için `seal_chunk`: checksum baytlarınkidir, boyut `chunk_space`'tir, `decode_blocks` her bloğun checksum'ını verir; başka bir chunk, sıfırlar ya da yarısı için hiçbir şey vermez.

#### `KURA_TEST(sha256_matches_the_standard)`
`""`, `"abc"`, 56 baytlık NIST dizgesi ve bir milyon `'a'` için bilinen özetleri (digest) kontrol eder. Sonra 100003 baytlık bir deseni 1, 63, 64, 65 ve 4096 parçalarıyla (64 baytlık blok sınırı civarında) hash'ler ve hepsinin tek seferlik özete eşit olduğunu kontrol eder.

### `Kura/tests/store_test.cpp` — deponun ana davranış testleri

Ayrıca özel `engine.hpp` dosyasını include eder (`kura::detail::failing_syncs` için). Çok sayıda `using` satırı isimleri içeri alır. Her test `TempFolder`, `kLoop` ile kurulmuş bir `Loop` ve `small(path)` seçeneklerini kullanır.

#### sabitler ve yardımcılar (anonim namespace)
- `kLoop`: `LoopOptions{.entries = 256, .buffer_count = 16, .buffer_size = 2048}`. Testler için döngü ayarları (io_uring kuyruk boyutu ve kayıtlı tamponlar; kesin anlamı Tsunagi'dedir, burada değil).
- `small(path)`: `chunk_size` 64 KiB ve `segment_size` 1 MiB olan `Options`. Küçük değerler, birkaç nesnenin chunk ve segment sınırlarını geçmesi içindir. (Chunk = tek bir sağlama toplamı olan birim; segment = bir veri dosyası `data/NNNNNNNN.seg`.)
- `make_bucket(loop, store, name)`: bir kova oluşturur, başarılı olduğunu kontrol eder.
- `error_of(result)`: bir `expected<void, Error>` değerinin hata olduğunu kontrol eder ve onu döndürür; böylece testler kodları karşılaştırabilir.

#### `buckets_have_rules`
Kötü isimler `ab`, `Upper`, `-start`, `end.`, `with space`, `a_b` için `Error::InvalidName` döner. `saves` oluşturmak çalışır; tekrar oluşturmak `BucketExists` verir; `buckets()` onu listeler. Boş olmayan bir kovayı silmek `BucketNotEmpty` verir; olmayan bir kovayı silmek `BucketNotFound`. Olmayan bir kovaya `put` `BucketNotFound` verir; boş anahtar ya da 1025 baytlık anahtar `InvalidName` verir (yani anahtar 1 ila 1024 bayttır).

#### `objects_come_back_whole`
İçerik türü ve metadata ile `hello` yazar. Boyutun 5 olduğunu, etag'in `hello` değerinin SHA-256'sına eşit olduğunu, `sequence == 2` olduğunu (kova oluşturma sequence 1'di) ve `created_ms > 0` olduğunu kontrol eder. Geri okur, `head` sonucunu kontrol eder (içerik türü, metadata, etag). Olmayan anahtar hem `head` hem `read` için `NotFound` verir. Boş bir nesne çalışır (boyut 0, boş okunur).

#### `a_big_object_streams_in_and_out`
3 MiB + 12345 baytlık bir nesneyi yazıcı (`store->put`) üzerinden, büyüyen tuhaf parça boyutlarıyla (`step = step*3 + 17`) akıtır; böylece yazmalar chunk sınırlarını her türlü şekilde geçer, sonra `finish`. Onu 7777 baytlık parçalarla geri okur. Sonra aralıkları (`Range{start, length}`) 0, 1, 65535, 65536, 65537, 1048576, size-1 başlangıçlarında ve 0, 1, 100, 65536, 200000 uzunluklarında okur ve `substr` ile karşılaştırır. Boyuta eşit bir başlangıç (uzunluk 1) ya da boyutu aşan bir başlangıç `InvalidRange` verir. Son olarak `stats().segments >= 3`.

#### `writers_say_no_to_misuse`
`max_object_size = 100` ile: 101 bayt yazmak `TooLarge` verir; yazıcı yine de `finish` edebilir (bir kez); ikinci `finish` `Finished` verir; bitirdikten sonra `write` `Finished` verir. Ayrıca `b-1` isminin geçerli bir kova adı olduğunu gösterir (rakamlar ve tire).

#### `overwrite_delete_and_list`
Altı anahtar yazar, birini üzerine yazar. `list("saves", "players/1/")` üç anahtarı bayt sırasında, `next` olmadan döndürür. Sayfalama: `list(prefix, after, limit)`: 2'lik ilk sayfada `next == "players/1/b"` olur (sonraki sayfa, sayfanın son anahtarından sonra başlar). İkinci sayfa 3 anahtar döndürür, `next` yoktur. `list("nothing")` `BucketNotFound` verir. Bir anahtarı silmek çalışır, tekrar silmek `NotFound` verir ve liste sonra 5 nesne içerir.

#### `a_reader_keeps_its_version`
200000 baytlık bir nesne üzerinde bir okuyucu açar, sonra anahtarı üzerine yazar ve siler. Okuyucu yine de eski tam baytları okur. Yani okuyucu, açtığı sürüme bağlıdır (okuyucular tuttuğu sürece eski baytlar diskte kalır).

#### `uploads_join_parts_without_copies`
Çok parçalı yükleme (multipart upload). `begin_upload` 32 karakterlik bir id dizgesi döndürür. Parçalar 3, 1 (yanlış baytlar, 5 uzunluğunda), 2, sonra doğru baytlarla tekrar 1: tekrar gönderilen parça eskisinin yerine geçer. Parça numarası 0 `InvalidPart` verir; bilinmeyen yükleme id'si `UploadNotFound` verir. Nesne tamamlanana kadar görünmez. `complete_upload` ile `{1,4}` (4 yok) veya `{1,1}` (tekrar) `InvalidPart` verir. `{1,2,3}` ile çalışır: boyut toplamdır, etag `-3` ile biter, `begin_upload`'dan gelen içerik türü korunur ve `stats().disk_bytes` değişmemiştir (bayt kopyalanmadı). Bütünün ve parça sınırını geçen bir aralığın okunması eşleşir. Tekrar tamamlamak `UploadNotFound` verir. Bir parçası olan ikinci bir yükleme `abort_upload` ile iptal edilir ve `stats().uploads == 0`.

#### `everything_survives_a_restart`
Kovalar, nesneler, üzerine yazmalar yazar, bir kovayı siler ve bir parçası olan bekleyen bir yüklemeyi bırakır. Sonra üç kez yeniden açar. Kovaları, baytları, metadata'yı ve `stats().sequence` değerini kontrol eder: 0 ve 1. turlarda kaydedilene eşit, 2. turda +1 (1. turda gerçekleşen tamamlama). 1. turda bir `snapshot` alır ve yüklemeyi tamamlar; 2. turda yükleme nesnesi `u`, `part` olarak okunur. Sonunda `log/` içinde en fazla 3 `.log` dosyası kalır; yani snapshot'lar ve yeniden başlatmalar eski log'ları temizler.

#### `changes_tell_a_replica_what_happened`
`kept_changes = 4` ile: kova oluşturma, iki put ve bir delete sonrasında `changes(0)` sırayla 4 değişiklik döndürür (`CreateBucket`, anahtar `a`, ..., sonuncusu sequence 4 ile `Delete`). `changes(2)` 2 döndürür; `changes(2, 1)` (limit 1) 1 döndürür. Beşinci bir yazmadan sonra en eskisi düşmüştür, bu yüzden `changes(0)` `TooOld` verir (replika her şeyi kopyalamalıdır), `changes(1)` hâlâ 4 döndürür. Replika (replica), bu depoyu izleyen deponun başka bir kopyasıdır.

#### `a_flipped_byte_is_found`
100000 baytlık bir nesne yazar, depoyu kapatır, `data/00000001.seg` dosyasının 50000. ofsetindeki bir biti (`0x20`) `pread`/`pwrite` ile çevirir, yeniden açar ve okuma `Error::Corrupt` verir (chunk sağlama toplamı bunu yakalar).

#### `a_torn_log_end_is_skipped`
`log/` içindeki her dosyaya 44 bayt çöp ekler (4 baytlık uzunluk `0x30` ve metin); bir kaydın ortasında çökmeyi taklit eder. Sonra iki kez: yeniden aç, eski veri okunabilir, yeni bir nesne yaz. Sonunda iki yeni nesne de vardır. Yani çöp kuyruk atlanır ve sonraki kayıtlar temiz bir noktadan sonra yazılır.

#### `compaction_gives_space_back`
50000 baytlık 60 nesne yazar. `k3` üzerinde bir okuyucu açar. `index % 5 == 3` olanlar dışındaki her anahtarı siler. `compact(loop, 0.5, done)` (sayı, bir segmentin yeniden yazılacağı ölü alan payıdır; kesin kural motordadır) `segments >= 2` ve `freed_bytes > 0` olan bir `CompactResult` döndürür ve `disk_bytes` küçülür. Önceden açılan okuyucu `k3` nesnesini hâlâ bütün okur. Yeniden başlatmadan sonra korunan 12 nesne hâlâ doğrudur ve listede 12 kayıt vardır.

#### `a_dropped_writer_stays_silent`
Bir yazıcı başlatır, 300000 bayt ile `write` çağırır ve cevaptan önce yazıcıyı yok eder. Yazma callback'i asla çağrılmamalıdır (`called` false kalır). Yarım nesne var olmaz ve depo diğerleri için çalışmaya devam eder. Yani bir yazıcıyı bırakmak güvenlidir ve onu sessizce iptal eder.

#### `many_loops_write_at_once`
Her biri kendi `Loop` döngüsüne sahip altı thread, paylaşılan tek bir depoya 40'ar nesne yazar (boyutlar `index*997 % 90000`). 240 yazmayı kontrol eder, sonra depoyu kapatıp yeniden açar ve her nesneyi, ayrıca `stats().objects == 240` ve `stats().sequence == 241` değerlerini kontrol eder. Deponun thread-güvenli olduğunu ve yazmaların tek bir log ve tek bir fsync paylaştığını gösterir (group commit).

#### `a_loop_that_stops_leaves_no_one_waiting`
`TempFolder(".")` kullanır (gerçek disk; fsync zaman alır). Yerel bir `burst(prefix, count)` tanımlar: her zaman havada 32 put bulunan bir döngü çalıştırır, `count` kadarı cevaplanana kadar, sonra döner (döngü dönmeyi bırakır). 20 tur, her turda iki thread: aynı depoda `quick` (100 yazma) ve `long_one` (340 yazma). Hızlı döngü, diğerinin hâlâ havada yazmaları varken durur; paylaşılan fsync grubu, durmuş döngüyü beklememelidir. Sonunda `objects == 20 * 440`. Durmuş bir döngü birini bekletirse test takılırdı (300 sn CTest zaman aşımı).

#### `small_objects_survive_a_lost_segment`
Log içinde taşınan küçük nesneler yazar (1000 ve 30000 bayt ve bir boş nesne); böylece cevapları segment dosyasını beklemedi. Kapatır, sonra `data/` içindeki her dosyayı 0 boyuta keser (bir elektrik kesintisi, segmentlerin sayfa önbelleğindeki (page cache) baytlarını kaybettirebilir). İki kez açar ve her nesne doğru okunur (`b` nesnesinin son sürümü olan 30000 bayt ve `empty` dahil). Yani log, segmentleri onarabilir.

#### `a_segment_number_is_never_given_twice`
Bir nesne yazar ve siler; yeniden başlatır ve compact eder (`result->segments == 1`: bir başlangıçtan sonra hiçbir şey son segmente yazmaz, compaction onu bütün alır); yeniden başlatır ve 200000 baytlık bir nesne yazar (doğrudan bir segmente gider); yeniden başlatır ve okur: yeni baytlar olmalıdır. Mesele şudur: yeni bir segment eski bir numarayı yeniden kullansaydı, log'un eski onarım baytları onun üzerine yazardı. Log hâlâ eski segment için bayt taşır.

#### `an_upload_without_its_part_still_opens`
Bir parçalı bir yükleme yapar, kapatır. Sonraki başlangıç yüklemeyi tamamlar (yeni bir log'a yazılır). Sonra test, ilk log'un son 8 baytını keser (bozuk sektör). Yeniden açma başarısız olmamalıdır: `kept` hâlâ okunur ve `pack.zip` `NotFound` olur (ikinci log, tekrar oynatmanın (replay) hiç görmediği bir parçayı adlandırır, bu yüzden tamamlama düşürülür).

#### `nothing_is_kept_after_a_failed_fsync`
`.sync = true` ile açar. `kura::detail::failing_syncs = 1` ayarlar (bir test kancası (hook): motordaki sonraki fsync, Linux'un yapabildiği gibi bir kez başarısız olur). Bir yazıcının `write` çağrısı çalışır, `finish` `Error::Io` verir. Sonraki bir `snapshot` da `Error::Io` verir ve hiçbir `snapshot` dosyası yoktur (bellekten bir snapshot yazmak, diske hiç ulaşmamış veriyi korumak olurdu). Sayaç 0'da biter. Bu kanca `engine.cpp` içinde okunur.

#### `strange_names_in_the_folders_are_left_alone`
`data/` ve `log/` içine tuzak dosyalar koyar: `zzzzzzzz.seg`, `0000000g.seg`, `.DS_Store`, `zzzzzzzzzzzzzzzz.log` ve `00000009.seg` adında bir klasör. Depo açılmalı, eski veriyi okumalı, 200000 baytlık bir nesne yazmalı ve tuzağa dokunmadan bırakmalıdır. Yani dosya isimleri sıkı biçimde ayrıştırılır (yalnızca hex rakamlar) ve başka her şey yok sayılır.

#### `a_small_range_reads_only_its_blocks`
256 KiB'lık chunk'lar. Blokların ve chunk'ların üzerindeki her türden aralık doğru baytları verir. Sonra diskte tek bir blokta bir bayt çevrilir: diğer bloklardaki aralıklar yine okunur, bu bloktaki bir aralık ve bütün nesne `Corrupt` olur. Blok checksum'ları bozuksa aralık bütün chunk'a döner.

#### `chunks_without_block_checksums_are_read_and_get_them_by_compaction`
Bir chunk'ın arkasını sıfırlar, eski bir sürümün deposu gibi. Aralıklar yine okunur ve bir compaction'dan sonra kopyanın blok checksum'ları vardır: başka bir bloktaki bozuk bayt artık önemli değildir.

#### `a_writer_takes_the_memory_it_needs`
Her birinde tek bayt olan 200 yazıcı birlikte heap'te 4 MiB'ın altında kalır (`mallinfo2`). 1 bayttan büyüyen adımlarla yazılan bir nesne bütün olarak geri okunur.

#### `a_part_that_is_replaced_while_it_is_joined_refuses_the_object`
400 parçalı 40 upload. `complete_upload` çalışırken başka bir thread parçaları başka boylarda yeniden gönderir. Ya gördüğü parçalarla başarılı olur ya da `InvalidPart` verir ve her nesne, yeniden başlatmadan sonra da, bütün okunur.

#### `uploads_have_limits`
Parça numaraları, parçalar birlikte `max_object_size`, `find_upload` ve `uploads`, `max_uploads` (`TooMany`) ve eski upload'ları unutan iki yerde de `upload_lifetime`.

#### `buckets_have_limits_and_take_their_uploads_along`
`max_buckets`. Nesneleri olan bir bucket upload'larını tutar. Silinen bir bucket onları da götürür ve aynı adlı yeni bir bucket eskisinden hiçbir şey almaz.

#### `pages_have_an_end`
Limit 0, `next`'i olmayan boş bir sayfa verir. 10050 nesne iki sayfada gelir, değişiklikleri de öyle.

#### `long_names_keep_fewer_changes`
Değişikliklerde 40 MB ad: en eskiler `kept_changes`'e gelinmeden atılır.

#### `a_chunk_from_a_store_with_bigger_segments_still_moves`
Chunk'larının ihtiyacından küçük segment'lerle açılan bir depo yine compact eder.

#### `the_store_follows_no_symlink`
Başkasının bir dosyasını gösteren bir `snapshot.tmp` değiştirilir ve o dosya olduğu gibi kalır. Segment ve log adlı symlink'ler yok sayılır, symlink olan bir `snapshot` açmayı durdurur.

### `Kura/tests/walk_test.cpp` — bir snapshot'ın ya da compaction'ın ortasında değişen bir depo

Motorun `before_step` kancasını kullanır: nesnelerin üzerindeki bir gezintinin her adımından önce, kilit boştayken çalışan bir fonksiyon. Böylece değişiklikler şansla değil, tam önemli anlarda gelir.

#### `BetweenSteps`, `Model`
`BetweenSteps` kancayı bir kapsam için ayarlar. `Model` bir depoyu rastgele değiştirir (put'lar, silmeler, upload'lar, silinip yeniden gelen bucket'lar, compaction'lar) ve ne tutması gerektiğini hatırlar; `check` her şeyi karşılaştırır, `leave_garbage` bir compaction'a iş bırakır.

#### `a_snapshot_misses_no_change_that_comes_meanwhile`
12 seed. Bir snapshot'ın her adımından önce 60 değişiklik ve her seferinde klasörün bir kopyası; öldürülen bir süreç bunu bırakır. Canlı depo, yeniden başlatmadan sonraki depo ve her kopya modelin dediğini tutmalı ve `changes` yeniden başlatmadan sonra aynı geçmişi vermelidir.

#### `compaction_moves_nothing_that_changed_meanwhile`
Aynısı bir compaction sırasında.

#### `other_threads_read_and_write_between_two_steps`
Her adım, yazan ve okuyan başka bir thread'i bekler. Kilidi tutan bir gezinti hiç bitmezdi.

#### `a_dropped_store_leaves_its_folder_alone`
60 tur: birkaç yazmada bir snapshot alan bir depo birinin ortasında gider ve sonraki klasörü hemen açar.

#### `writers_can_finish_after_their_store`
Hâlâ açık olan bir yazıcı, son `shared_ptr<Store>` gittikten sonra bitirir.

#### `short_runs_get_a_snapshot_too`
Her biri bir snapshot için çok az yazan 40 başlangıç birlikte bir tane alır.

### `Kura/tests/record_test.cpp` — hiçbir deponun yazmadığı kayıtları olan loglar

Kayıtları elle yazar (`record`, `put_payload`), checksum'ları uyar.

#### `an_object_that_does_not_fit_its_chunks_is_corrupt`
Chunk'ların toplamı olmayan bir boyut, segment'inin sonunun arkasında ya da olmayan bir segment'te bir chunk, yanlış bir checksum: depo geri kalan her şeyle açılır, yalnızca bu nesne `Corrupt` verir ve silinebilir.

#### `a_record_that_no_store_wrote_stops_the_open`
Çok erken biten kayıtlar, segment'inden önce başlayan ya da taşan chunk'lar, bilinmeyen bir tür: açma `Corrupt` verir.

#### `changed_records_never_break_the_process`
Gerçek bir logun tek bir kaydı 400 kez başka baytlar alır. Depo ya açılır, okunabilir, compact ve snapshot edilebilir ya da `Corrupt` der. Sanitizer'larla çalıştır.

#### `records_behind_a_broken_one_are_counted_and_kept`
Altı nesne, sonra log zarar görür. Sonda yarım bir kayıt ve sıfırlar: okunmayan bir şey yoktur ve depo compact eder. Üçüncü nesnede değişen tek bir bayt: ondan önceki ikisi yerindedir, üç kayıt okunmamıştır ve `compact` `Corrupt` verir. Depo yeni bir nesne alır; bir snapshot'tan sonra log `.log.broken` diye durur. Sonraki açılışta üç nesne vardır, okunmayan yoktur ve depo yeniden compact eder.

#### `a_record_missing_between_two_logs_is_counted`
Kayıtlı üç log ve ilkinin arkasında boş bir tane, ve ilkinin son kaydı bozuktur: dosyasında arkasından sağlam bir şey gelmez. Açılışta yedi nesnenin altısı vardır, bir kayıt okunmamıştır ve `compact` `Corrupt` verir. Bir snapshot'tan sonra sonraki açılışta okunmayan yoktur ve ilk log `.log.broken` diye durur.

### `Kura/tests/crash_test.cpp` — cevabı verilmiş yazmalar `kill -9` sonrası da kalır

İki test. Gerçek süreçler kullanır: `fork`, bir pipe, `SIGKILL`.

#### anonim `options(path)`
Seçenekler: `chunk_size` 32 KiB, `segment_size` 512 KiB, `snapshot_after` 64 KiB. Küçük sayılar, compaction ve snapshot'ların sık olması içindir. (`snapshot_after`, deponun kendiliğinden snapshot yazdığı boyuttur; kesin kural motordadır.) Aynı fonksiyon `power_test.cpp` içinde de vardır.

#### `size_of(version)`
`version * 7919 % 150000`: bir sürüm için nesne boyutu; böylece beklenen baytlar `pattern(size_of(v), v)` olur ve ebeveyn bunları yalnızca sürüm numarasından yeniden kurabilir.

#### `child(path, out, first_version, seed)` (`[[noreturn]]`)
Öldürülecek süreç. Kendi döngüsünde bir depo açar, yoksa `crash` kovasını oluşturur, sonra sonsuza kadar 20 eylemden rastgele birini seçer:
- 0-14 (yüzde 75): `k0..k39` anahtarlarından birine put. Önce `I key version` yazar (pipe'a `dprintf` ile), `pattern(size_of(version), version)` değerini put eder, başarılıysa `P key version` yazar, `version++`.
- 15-17: delete. `I key 0` yazar, siler, başarılıysa `D key 0` yazar.
- 18: `compact(loop, 0.6, ...)`.
- 19: `snapshot`.
Neden "önce niyet": depo yazmayı tamamlayabilir ve cevap satırı yazılmadan önce öldürülebilir.

#### `KURA_TEST(acknowledged_writes_survive_kill_9)`
`expected` tutar (anahtardan sürüme; 0 silinmiş ya da hiç yazılmamış demektir). 25 tur:
1. Bir pipe yap, `fork`. Çocuk `child(...)` çalıştırır, seed = tur.
2. Ebeveyn 20 ms ile 420 ms arası uyur (rastgele; bazen çok erken ölür), `SIGKILL` gönderir, `waitpid` yapar.
3. Pipe'ı sona kadar okur. Yarım son satırı keser (`lines.substr(0, rfind('\n') + 1)`).
4. Satırları ayrıştırır: `I`, `unsure` değerini ayarlar ve `next_version` değerini sürümün ötesine yükseltir (böylece sonraki çocuk hiç bir sürümü yeniden kullanmaz); `P`/`D`, `expected[key]` değerini ayarlar ve `unsure` değerini temizler; `answers` sayar.
5. Depoyu ebeveynde yeniden açar. `unsure` anahtarının expected kaydı yoksa, beklenen 0'dır.
6. Her beklenen anahtar için okur. `holds(state)`: state 0 ise hata `NotFound` demektir; aksi halde baytlar `pattern(size_of(state), state)` değerine eşittir. Beklenen durum geçerliyse, ya da anahtar unsure anahtarıysa ve unsure durumu geçerliyse geçer. Aksi halde bir mesaj basar ve `KURA_CHECK(false)`. Unsure durumu geçerliyse `expected` ona güncellenir (sonraki tur diskteki durumdan başlar).
7. Listelenen her nesne (`list("crash", "", "", 100000)`) `size == object.size` ile bütün okunmalıdır.
Sonunda `answers > 100` (böylece test gerçek iş yapmış olur).
Not: `kill -9` sayfa önbelleğini kaybettirmez; yani bu test süreç çökmesine karşı güvenliği kanıtlar, elektrik kesintisine karşı değil (o `power_test`'tir).

#### `KURA_TEST(calls_in_the_air_survive_kill_9_during_snapshots)`
30 tur `run_lanes`, 30 ile 430 ms sonra öldürülür. Her iki turdan biri fsync'siz çalışır; o kadar hızlıdır ki öldürme neredeyse her seferinde bir snapshot'ın ortasına denk gelir. Bu sırada bir thread pipe'ı okur, yoksa lane'ler onu doldururdu. Her öldürmeden sonra açılan depoda `LaneBook::check`.

### `Kura/tests/disk_full_test.cpp` — dolu bir disk, yer açılana kadar değişiklikleri tutar

#### sabitler ve yardımcılar
- `kLoop`: `.entries = 256, .buffer_count = 16, .buffer_size = 2048` olan döngü seçenekleri.
- `small(path)`: chunk 64 KiB, segment 1 MiB.
- `limit_files(bytes)`: `RLIMIT_FSIZE` üzerinde `getrlimit`/`setrlimit`: bu sürecin bir dosyasının büyüyebileceği en büyük boyut. Bu, "yer kalmadı"yı taklit eder: sınırı aşan yazmalar süreci öldürmek yerine hatayla başarısız olur (test `SIGXFSZ` sinyalini yok sayar).
- `log_size(folder)`: `<folder>/log` içindeki en büyük dosya boyutu (böylece sınır tam olarak mevcut log boyutuna ayarlanabilir).
- `image_of(folder)`, `write_image(files, folder)`: bir deponun bütün dosyalarını belleğe okur ve başka bir yere yazar; alınırken diskte yer istemeyen bir çökme görüntüsü.

#### `KURA_TEST(a_full_disk_holds_changes_until_it_has_room)`
1. Bir kova ve `kept` ile `gone` adlı iki nesne yap.
2. `SIGXFSZ` sinyalini yok say, dosya sınırını mevcut log boyutuna ayarla (log büyüyemez).
3. `remove("saves", "gone")` başlat. Delete kaydı log'a ulaşamaz, bu yüzden depo bekler ve yeniden dener; callback henüz çağrılmamalıdır.
4. 500 ms sonra (`meanwhile` zamanlayıcısı): delete'in cevaplanmadığını kontrol et; sonra `remove("saves", "kept")` hemen `Error::Io` ile reddedilmelidir ("bir kayıt beklerken yeni hiçbir şey kabul edilmez").
5. 1500 ms sonra (`room` zamanlayıcısı): sınırı kaldır (`RLIM_INFINITY`).
6. İlk delete cevaplanana kadar `drive` et. Başarılı olmuş olmalı ve en az 1500 ms sürmüş olmalıdır.
7. Depo devam eder: `gone` `NotFound` olur, `kept` vardır, yeni bir put çalışır.
8. Kapat ve yeniden aç: `gone` hâlâ yok, `kept` ve `after` var. Yani delete ve ondan sonra gelen her şey log'dadır.
Yan etki: test sürecinin `RLIMIT_FSIZE` değerini değiştirir; başarısızlıkta sınır düşük kalabilir, ama süreç zaten durur (abort).

#### `KURA_TEST(a_disk_that_stays_full_breaks_nothing)`
`log_tries` 2 iken yeri olmayan bir silme iki saniye sonra `NoSpace` verir, yeni bir bucket ve bir snapshot da öyle. Sonra sınır kalkar ve aynı depo yeniden başlatılmadan değişiklik alır. Yeniden başlatmadan sonra silme yerindedir.

#### `KURA_TEST(a_store_that_is_dropped_on_a_full_disk_writes_nothing_later)`
Bir silmenin kaydı yeniden denenirken depo gider. Çağıran hatasını alır, başka bir depo klasörü hemen açar ve onda çalışır ve bir saniye sonra ilkinden loga hiçbir şey gelmemiştir.

#### `KURA_TEST(new_objects_leave_room_for_the_rest)`
`room_of_disk`, 1 MiB yedek alanı olan neredeyse dolu bir diski oynar: önce put'lar durur, sonra baytı olmayan nesneler ve yeni bucket'lar, silmeler asla.

#### `KURA_TEST(compaction_works_with_the_room_there_is)`
İçinde giderek daha çok canlı şey olan üç segment. Yer yokken yalnızca ölü olan gider, iki kopyalık yerle bir sonraki, hiçbir şey sığmayınca `NoSpace`.

#### `KURA_TEST(a_segment_stays_until_the_log_let_go_of_it)`
Bir silmenin kaydı yer beklerken bir compaction segment'ini boş bulur. Dosya, kayıt yazılana kadar kalmalıdır. Compaction yanıt verdiğinde test deponun bütün dosyalarını belleğe okur (`image_of`), o an bir çökme bunu bırakırdı, ve ondan ikinci bir depo açar (`write_image`): silme orada olmalıdır. Silme ve compaction aynı fsync'i bekler; yanıtları bu yüzden her sırada gelebilir ve test ikisini de bekler.

### `Kura/tests/power_test.cpp` — elektrik kesintisi ve başarısız fsync testleri (FUSE gerekir)

Yalnızca `fuse3` bulunursa derlenir. `KURA_POWERCUT_FS` makrosu (CMake tarafından ayarlanır) `powercut_fs` ikilisinin yolunu tutar. Ayrıca `posix_spawn`, `fusermount3` ve `mountpoint` komutunu kullanır; bu yüzden bunlar makinede bulunmalıdır.

#### anonim `options(path)` ve `size_of(version)`
`crash_test.cpp` içindekilerle aynı.

#### `run(arguments)`
Bir programı adıyla çalıştırır (`posix_spawnp`), stderr'i `/dev/null` yönüne çevrilmiş olarak (meşgul bir mount yeniden denenir ve şikayetleri çıktıyı doldururdu), `waitpid` ile bekler, çıkış kodunu döndürür; spawn başarısız olduysa ya da normal çıkmadıysa -1 döndürür.

#### `mount(state, point, seed)`
`powercut_fs` daemon'unu `powercut_fs <state> <seed> <point> -f -s` olarak başlatır (`-f` ön planda, `-s` tek thread), `posix_spawn` ile. Sonra 200 defaya kadar (20 ms arayla, yaklaşık 4 sn) `mountpoint -q <point>` çalıştırır; klasör başka bir dosya sistemine ait olduğunda mount hazırdır. Daemon pid'ini döndürür. Hiç hazır olmazsa `KURA_CHECK(false)`.

#### `cut_power(daemon, point)`
Elektrik kesintisinin kendisi: `fusermount3 -u <point>` komutunu başarılı olana kadar çalıştırır (en fazla 200 deneme, 20 ms arayla; öldürülen süreç, çekirdek halkasını (ring) kapatırken mount'u bir an tutabilir), sonra daemon için `waitpid`. Daemon unmount edildiğinde, onun `destroy` callback'i (`powercut_fs.cpp` içindeki `stop`) "diski" state klasörüne yazar.

#### `child(path, out, first_version, seed)`
`crash_test.cpp` içindeki ile aynı rastgele yazıcı (aynı `I/P/D` satırları, aynı eylem karışımı).

#### `flood(path, out, first_version)` (`[[noreturn]]`)
Bir depo açar, `crash` kovasını yapar. Sonra aynı anda havada 16 put "şeridi" (lane) tutar: `issue` sonraki sürümü alır, anahtar `c<version>`, `put_bytes` ile yazar; callback içinde pipe'a `P` veya `F` (başarısız) yazar ve yalnızca başarılı bir put sonrakini başlatır (başarısızlıktan sonra şerit durur, "depo o zaman bozuktur"). Sonra sonsuza kadar drive eder ve `_Exit(0)` (normalde hiç ulaşılmaz; ebeveyn onu öldürür).

#### `KURA_TEST(a_failed_fsync_breaks_no_promise)`
Amaç: tutuldu diye cevaplanmış hiçbir put, bir fsync başarısız olsa bile kaybolmamalıdır (başarısız sayfaların temiz işaretlendiği ve sonraki fsync'in evet dediği Linux davranışı). 12 tur. Her tur: `POWERCUT_FAIL_SYNC` ortam değişkenini 4 ile 63 arası rastgele bir sayıya ayarla (n. fsync başarısız olur), mount et, sonra `unsetenv`. `flood` işlemini mount'un içine `fork` et. 800 ms ile 1500 ms uyu, çocuğa `SIGKILL` gönder, `cut_power`. Pipe'ı ayrıştır: her `P` `kept` içine girer; `F` turu başarısız olarak işaretler; `next_version` görülen en büyük sürümün 1000 ötesine atlar. State klasöründe `store` yoksa `kept` boş olmalıdır. Aksi halde depoyu state klasöründen aç (yalnızca disk) ve her kept anahtarı tam olarak `pattern(size_of(v), v)` olarak okunmalıdır. Sonunda `failed_rounds > 0` (böylece hata gerçekten oluşmuş olur).

#### `KURA_TEST(acknowledged_writes_survive_a_power_cut)`
20 tur. Mount et (seed `round*31+5`), `child` fork et, 300 ms ile 1800 ms uyu, `SIGKILL`, `cut_power` (yalnızca sahte sayfa önbelleğinde yaşayan her şey, rastgele bir kısım dışında kaybolur). Satırları tıpkı crash testindeki gibi ayrıştır. Henüz `store` klasörü yoksa `answers` 0 olmalıdır. State klasöründen yeniden aç, aynı "beklenen ya da unsure" kontrolünü uygula. Crash testinden fark: eksik bir anahtar `BucketNotFound` da olabilir (kovanın kendisi, hiçbir cevaptan önce fsync edilmediyse kaybolabilir... (belirsiz: test yalnızca bu hataya izin verir; nedenini söylemez)). Liste yalnızca `list` başarılı olursa gezilir. Sonunda `answers > 50`.

#### `KURA_TEST(calls_in_the_air_survive_a_power_cut_during_snapshots)`
Sahte dosya sisteminde 20 tur `run_lanes`, sonra elektrik kesintisi ve `LaneBook::check`. Yerini çok erken alan bir snapshot'ı bulan test budur: örneğin küçük nesnelerin segment'leri diskte olmadan önce.

### `Kura/tests/powercut/powercut_fs.cpp` — unutan sahte dosya sistemi (FUSE programı)

Bağımsız bir program (test değil). Her şeyi bellekte tutan ve bir diskin önündeki sayfa önbelleği gibi davranan bir FUSE dosya sistemidir. FUSE dosya sistemi, çekirdeğin bir mount noktasındaki her dosya işlemi için çağırdığı kullanıcı alanı (user-space) programıdır. "Diske" (bir state klasörü) yalnızca fsync edilmiş veri ulaşır. Bir dizin girdisi (bir isim) diske ancak klasörü fsync edildikten sonra ulaşır. Unmount, elektrik kesintisidir: state klasörünü yazar ve senkronlanmamış yazmaların rastgele bir kısmını korur.

Kullanım: `powercut_fs <state folder> <seed> <mount point> [fuse options]`. State klasörü mount sırasında okunur ve kesintide yeniden yazılır. `POWERCUT_FAIL_SYNC=n` ortam değişkeniyle, bir dosyanın n. fsync işlemi `EIO` ile başarısız olur.

Bütün durum globaldir ve tek bir `std::mutex mutex` ile korunur (her işlem `std::scoped_lock` alır). Yine de `-s` ile tek thread olarak çalıştırılır.

#### `struct Write`
Son fsync'ten sonraki tek bir yazma: `truncate` (bool), `offset`, `bytes`. `truncate` ile `bytes` boştur ve `offset` yeni boyuttur.

#### `struct Node`
Bir dosya ya da klasör: `folder`, `data` (okuyucunun şu an gördüğü), `durable` (diskin sahip olduğu), `pending` (son fsync'ten sonraki yazmalar, sırayla). `NodePtr`, bir `shared_ptr<Node>` değeridir.

#### globaller
- `live`: yoldan node'a; okuyucunun şu an gördüğü isimler.
- `durable`: yoldan node'a; diskin sahip olduğu isimler.
- `handles`, `next_handle`: dosya tanıtıcı (handle) numarasından node'a (açık bir dosyanın `fh` değeri), 1'den başlar.
- `state`: state klasörü yolu.
- `dice`: argümandan tohumlanan `mt19937_64`.
- `fail_at`: başarısız olan fsync numarası (0 = hiçbiri). `syncs`: sayılan fsync'ler.

#### `parent_of(path)`
Bir yolun klasör kısmı (en üst seviye dosyalar için `/`).

#### `find(path, info)`
Önce tanıtıcıya (`info->fh`) göre, yoksa `live` içinde yola göre bir node bulur. Yoksa null. Tanıtıcıyla arama, açık bir dosyanın yeniden adlandırıldıktan ya da unlink edildikten sonra da çalışması demektir.

#### `remember(node)`
Bir node'a yeni bir tanıtıcı numarası verir ve onu döndürür.

#### `write_into(data, offset, bytes)`
Bir dizgeye bir ofsette bayt yazar, gerektiğinde sıfırlarla büyütür (seyrek (sparse) tarzı yazma).

#### `load(folder)`
Başlangıçta state klasörünü özyinelemeli okur. Kök node'u ve her girdi için bir node yapar; dosyalarda `data` ve `durable` baytlara ayarlanır. Yüklenen her şey durable sayılır (önceden diskteydi). Node'ları hem `live` hem `durable` içine koyar.

#### `cut()`
Elektrik kesintisi. State klasörünü siler ve yeniden oluşturur. `durable` içindeki her node için (yani yalnızca klasörüne fsync ile yazılmış isimler): klasörler oluşturulur; dosyalar `durable` baytlardan başlar ve sonra her bekleyen yazma 2'de 1 olasılıkla hayatta kalır (`dice() % 2 == 0` onu atlar). Hayatta kalan bir truncate yeniden boyutlandırır. Hayatta kalan bir veri yazması 4096 baytlık bloklar halinde uygulanır, her blok 4'te 3 olasılıkla hayatta kalır (`dice() % 4 != 0`). Böylece bloklar diske herhangi bir sırada ulaşır ve bazıları kaybolur, yırtık bir yazma (torn write) gibi. Sonra dosyayı yazar. Yan etki: state klasörünü siler, bu yüzden program ortada ölürse eski durum kaybolur (belirsiz: buna karşı bir koruma yok).

#### `start(conn, config)` (FUSE `init`)
`nullpath_ok = 0` ayarlar (klasör senkronu yoluna ihtiyaç duyar), `hard_remove = 1`, `direct_io = 1` (kendi çekirdek sayfa önbelleği yok) ve sıfır öznitelik, girdi ve negatif zaman aşımı ayarlar (böylece çekirdek her zaman sorar).

#### `stop(private)` (FUSE `destroy`)
Unmount'ta çağrılır; kilidi alır ve `cut()` çağırır.

#### `getattr`
Modu (`S_IFDIR | 0755` ya da `S_IFREG | 0644`), bağlantı sayısını, boyut = `data.size()`, sahip = mevcut uid ve gid, blok boyutu 4096, blok sayısını döndürür. Yoksa `-ENOENT`.

#### `readdir`
`.`, `..` ve ebeveyni o klasör olan her `live` ismini listeler. Her seferinde bütün map'i tarar (yavaş ama basit).

#### `make_folder` (`mkdir`)
Yalnızca `live` içinde bir klasör node'u oluşturur (üst klasörü fsync edilene kadar durable değildir). Varsa `-EEXIST`.

#### `create`
Yoksa `live` içinde bir dosya node'u oluşturur; var olan bir dosyada `O_EXCL` ile `-EEXIST` döndürür. Bir tanıtıcı geri verir. Not: `O_EXCL` olmadan var olan bir dosya yeniden kullanılır ve burada truncate edilmez (çekirdek `O_TRUNC` bayrağını ayrı bir yoldan geçirir, belirsiz).

#### `open`
Yoksa `-ENOENT`. Bir dosyada `O_TRUNC` ile: `data` temizlenir ve 0'a truncate eden bekleyen bir yazma kaydedilir. Bir tanıtıcı döndürür.

#### `release`
Tanıtıcıyı unutur.

#### `read`
`data` içinden okur (okuyucunun şu an gördüğü, senkronlanmamış yazmalar dahil). Sona ya da ötesine denk gelirse 0 döndürür, aksi halde en fazla `size` bayt kopyalar.

#### `write`
`data` içine yazar ve baytların bir kopyasıyla bekleyen bir `Write` ekler. Boyutu döndürür. `durable` değerine hiçbir şey dokunmaz.

#### `truncate`
`data` boyutunu değiştirir, bekleyen bir truncate ekler.

#### `sync` (FUSE `fsync`)
Fsync'leri sayar. `fail_at > 0` ise ve bu `fail_at` numaralı fsync ise: `pending` listesini temizler (çekirdek, hatadan sonra sayfaları temiz işaretler: okuyucular veriyi hâlâ görür, ama o hiçbir zaman yazılmayacaktır) ve `-EIO` döndürür. Aksi halde bekleyen her yazmayı sırayla `durable` değerine uygular ve `pending` listesini temizler, 0 döndürür. Yani başarısız bir fsync'ten sonra o dosyanın sonraki fsync'i başarılı olur ve kayıp baytlar sessizce hiçbir zaman diskte olmaz: `nothing_is_kept_after_a_failed_fsync` ve `a_failed_fsync_breaks_no_promise` testlerinin karşı koruduğu tam tuzak budur.

#### `sync_folder` (FUSE `fsyncdir`)
O klasörün isimlerini durable yapar: klasörün her doğrudan çocuğunu `durable` içinden siler, sonra `live` içindeki her doğrudan çocuğu `durable` içine kopyalar. (Bir dosyanın baytları olduğu gibi kalır: aynı node'a işaret eder.) Null yol ile `-EINVAL`. Kura'nın bir klasörde dosya oluşturduktan ya da yeniden adlandırdıktan sonra o klasörü fsync etmesi gerekmesinin nedeni budur.

#### `remove_file` ve `remove_folder` (`unlink`, `rmdir`)
İsmi yalnızca `live` içinden siler (klasör fsync edilene kadar disk onu hâlâ tutar). Yoksa `-ENOENT`. `remove_folder` klasörün boş olup olmadığını kontrol etmez (belirsiz: boşluk kontrolü yok).

#### `rename`
`live` içinde node'u bir isimden diğerine taşır. Bayraklar argümanı yok sayılır. Yeniden adlandırılan bir klasörün çocuklarını taşımaz (belirsiz: bu testlerin gösterdiği kadarıyla Kura yalnızca dosyaları yeniden adlandırır).

#### `statfs`
Büyük bir boş disk taklit eder (4096'lık `1 << 24` blok, yarısı boş), isim azami uzunluğu 255.

#### `set_times` (`utimens`)
Hiçbir şey yapmaz ve 0 döndürür.

#### `fallocate`
Yalnızca dosyayı büyüten `mode == 0` işlemini kabul eder: `data` boyutunu değiştirir ve yeni boyuta bekleyen bir truncate kaydeder (boyut değişikliğini bekleyen bir yazma olarak modeller). 0 döndürür.

#### `main`
En az 3 argüman gerekir (state, seed, mount noktası), yoksa kullanımı basar ve 1 döndürür. `state` yolunu mutlak yapar, `dice` tohumlar, `POWERCUT_FAIL_SYNC` değerini `fail_at` içine okur, state klasörünü oluşturur, `load` eder, `fuse_operations` tablosunu doldurur, fuse argüman listesini kurar (program adı artı üçüncü argümandan sonraki her şey; yani mount noktası ve seçenekler) ve `fuse_main` döndürür.

### `Kura/benchmarks/store_bench.cpp` — bir depoyu gerçek diskte ölçer

Kullanım: `store_bench <ölçülecek diskteki boş klasör> [threads]` (varsayılan 4 thread). `BENCH_NOSYNC` ortam değişkeni ayarlı değilse her yazma yalnızca fsync sonrasında cevaplanır (ayarlıysa `.sync = false`; diskin dışındaki her şeyin sınırını gösterir). Kök `CMakeLists.txt` tarafından `store_bench` hedefi olarak derlenir; hiçbir şey onu otomatik çalıştırmaz.

#### sabitler (anonim namespace)
`kSmallPerThread` thread başına 20000 küçük yazma, `kSmallSize` 4096 bayt, `kSmallInFlight` 64, `kLargePerThread` thread başına 32 büyük nesne, `kLargeSize` 8 MiB, `kLargeInFlight` 4, `kReadPiece` 1 MiB.

#### `drive(loop, done)`
Testlerdeki ile aynı: 1 ms'lik uyanık tutma zamanlayıcısı ve `done` olana kadar `loop.wait()`.

#### `put_many(loop, store, prefix, count, size, in_flight)`
`bench` kovasına `size` baytlık `count` nesne yazar, anahtarlar `prefix + number`, havada `in_flight` put tutar. Bir `next` lambda'sı bir put başlatır; callback'i cevabı sayar, hepsi cevaplanınca `done` ayarlar ve sonrakini başlatır. Herhangi bir hatada `put failed: ...` basar ve `std::exit(1)` çağırır. Paylaşılan baytlar, `'k'` karakterlerinden oluşan tek bir `shared_ptr<string>` değeridir.

#### `read_many(loop, store, prefix, count)`
`count` nesneyi tek tek okur, her biri `reader->read` ile 1 MiB'lık parçalarla, parçalar arasında `drive` kullanarak. Bayt sayılarını toplar ve toplamı döndürür. Hatada çıkar. Okumalar her chunk'ın sağlama toplamını kontrol ettiği için hız bunu da içerir.

#### `on_threads(threads, step)`
`threads` adet `std::jthread` başlatır, her biri kendi `Loop` döngüsüne (256 entry) sahiptir ve `step(loop, thread)` çalıştırır. `workers.clear()` hepsini join eder; yani dönen süre (saniye) en yavaş olanın süresidir.

#### `main`
1. Klasör argümanı gerekir. Thread sayısı argv[2]'den (atoi) ya da 4.
2. Bir döngüde `path = argv[1]` ile bir depo açar ve `bench` kovasını oluşturur.
3. Küçük yazma aşaması: bütün thread'ler 20000 x 4096 bayt, havada 64, önek `small/<thread>/` ile `put_many` yapar.
4. Büyük yazma aşaması: 32 x 8 MiB, havada 4, önek `large/<thread>/`.
5. Okuma aşaması: her thread kendi büyük nesnelerini geri okur.
6. Thread sayısını, saniyedeki küçük yazma sayısını, büyük yazma MB/s ve okuma MB/s değerlerini (ve toplam okunan MB) basar.
Sınır durumları: boş olmayan bir klasör eski veriyi karıştırırdı (kullanım "boş klasör" der); hatalı bir sayının `atoi` sonucu 0 thread verir, bu da sıfıra bölmeye yol açardı (belirsiz: kontrol edilmez).

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| `KURA_WATCHDOG` (env) | saniye | `main` içinde `alarm()`: takılan bir test ikilisini öldürür, böylece yığınlar nerede beklediğini gösterir |
| `KURA_POWERCUT_FS` (derleme tanımı) | `powercut_fs` yolu | `power_test` hangi FUSE ikilisini başlatır |
| `POWERCUT_FAIL_SYNC` (env) | n | sahte dosya sistemindeki n. fsync `EIO` döndürür |
| `BENCH_NOSYNC` (env) | herhangi bir değer | benchmark fsync'i kapatır |
| CTest `TIMEOUT` | 300 sn | test ikilisi başına |
| `kLoop` (store_test, disk_full_test) | entries 256, buffer_count 16, buffer_size 2048 | döngü seçenekleri |
| `small()` seçenekleri | chunk 64 KiB, segment 1 MiB | store_test ve disk_full_test içindeki depo seçenekleri |
| crash/power `options()` | chunk 32 KiB, segment 512 KiB, `snapshot_after` 64 KiB | küçük, böylece compaction ve snapshot'lar olur |
| `size_of(version)` | `version * 7919 % 150000` | crash testlerinde nesne boyutu |
| crash turları | 25 (uyku 20-420 ms), `answers > 100` | crash_test |
| power turları | 20 (uyku 300-1800 ms), `answers > 50` | power_test kesinti testi |
| lane turları | 30 öldürme (30-430 ms), 20 elektrik kesintisi; her birinin 6 anahtarı olan 12 lane | crash_test, power_test |
| başarısız fsync turları | 12, 4..63 arasında başarısız, uyku 800-1500 ms, 16 şerit | power_test fsync testi |
| crash testlerinde anahtar uzayı | `k0..k39`, kova `crash` | |
| `cut()` hayatta kalma şansı | bekleyen yazma 1/2; 4096 baytlık blok 3/4 | `powercut_fs` içinde |
| `fuse_config` | `direct_io=1`, `hard_remove=1`, `nullpath_ok=0`, zaman aşımları 0 | `start` içinde |
| test edilen anahtar sınırları | 1 ila 1024 bayt | `buckets_have_rules` |
| bench boyutları | küçük 4096 B x 20000/thread (havada 64); büyük 8 MiB x 32/thread (havada 4); okuma parçası 1 MiB; varsayılan 4 thread | `store_bench.cpp` |

## Isıran şeyler

- `KURA_CHECK` süreci durdurur (abort). Başarısız tek bir kontrol, o ikilideki sonraki bütün testleri öldürür ve `TempFolder` klasörünü geride bırakır (yıkıcı (destructor) abort sırasında çalışmaz).
- Takılma bir hatadır, bir başarısızlık mesajı değil: bir callback hiç tetiklenmezse `wait` ve `drive` sonsuza kadar döner. Hata ayıklarken `KURA_WATCHDOG` kullanılır; CTest 300 sn'de öldürür.
- `drive` 1 ms'lik zamanlayıcıya ihtiyaç duyar: başka bir döngüden gelen bir post, döngüyü canlı tutmaz.
- `/tmp` çoğu zaman bellektir (tmpfs) ve orada fsync bedavadır. fsync süresine bağlı testler (`a_loop_that_stops_leaves_no_one_waiting`) gerçek bir disk için `TempFolder(".")` kullanır.
- Crash testlerinde niyet satırı çağrıdan önce yazılmalıdır. "Unsure" anahtar iki durumdan birinde olabilir; `expected` değerini diskin gösterdiğine göre güncellemeye devam edin, yoksa sonraki tur başarısız olur.
- `next_version` her zaman ileri gitmelidir (crash testinde +1, failed fsync testinde +1000), yoksa yeni bir çocuk aynı sürüm numarasını başka baytlarla yazabilir.
- Ebeveyn, pipe'ın son yarım satırını atmalıdır. Öldürülen bir çocuk kısmi bir satır bırakabilir.
- `power_test` için fuse3 geliştirme dosyaları, `fusermount3`, `mountpoint` ve `/dev/fuse` kullanma izni gerekir. pkg-config ile fuse3 yoksa test sadece derlenmez; bu yüzden bir CI makinesi, en önemli dayanıklılık testini hiçbir uyarı olmadan atlayabilir.
- `powercut_fs`, bir dizin girdisini yalnızca `fsyncdir` sonrasında durable olarak modeller. Bir dosyayı oluşturup ya da yeniden adlandırıp klasörü fsync etmeyi unutan Kura kodu burada başarısız olur, tmpfs üzerinde değil.
- `a_segment_number_is_never_given_twice` ve `small_objects_survive_a_lost_segment`, motorun tasarım kurallarını kodlar (log segmentleri onarır; segment numaraları asla yeniden kullanılmaz). Bu kuralları değiştirmek onları bilerek bozar.
- `store_test.cpp`, `walk_test.cpp`, `record_test.cpp`, `disk_full_test.cpp` ve `checksum_test.cpp`, `../src` içinden özel başlıkları include eder (`engine.hpp`, `encoding.hpp`, `checksum.hpp`, `chunk.hpp`); onları taşımak ya da yeniden adlandırmak testleri bozar.
- Motorun kancaları (`failing_syncs`, `room_of_disk`, `log_tries`, `before_step`) globaldir: birini ayarlayan test onu geri koyar.
- `disk_full_test` bütün süreç için `RLIMIT_FSIZE` değerini düşürür; onu kendi ikilisinde tutun.
- Benchmark herhangi bir hatada süreçten çıkar ve boş bir klasör bekler.

## Nasıl değiştirilir

1. Var olan bir ikiliye yeni bir test eklemek: `Kura/tests/store_test.cpp` dosyasını (ya da uygun olan dosyayı) açın, `KURA_TEST(my_new_rule) { TempFolder folder; Loop loop(kLoop); auto store = open_store(loop, small(folder.path())); ... }` yazın. Her callback'li çağrının etrafında `wait<...>()`, kontroller için `KURA_CHECK` kullanın. Otomatik kaydedilir ve çalışır; CMake değişikliği gerekmez.
2. Yeni bir test ikilisi eklemek: `support.hpp` dosyasını include eden, `KURA_TEST` içeren `Kura/tests/my_test.cpp` oluşturun ve `Kura/tests/CMakeLists.txt` dosyasına `kura_add_test(my_test my_test.cpp)` ekleyin. `main`, `support.cpp` içinden gelir; bu yüzden kendi `main` fonksiyonunuzu yazmayın.
3. Sahte diske yeni bir hata eklemek: `Kura/tests/powercut/powercut_fs.cpp` içine durum ekleyin (`fail_at` gibi), `main` içinde bir ortam değişkeni okuyun, ilgili FUSE fonksiyonunda uygulayın (`sync` fonksiyonunun `POWERCUT_FAIL_SYNC` için yaptığı gibi), sonra `power_test.cpp` içinde `mount` çağrısından önce env değişkenini ayarlayın ve sonra kaldırın, `a_failed_fsync_breaks_no_promise` testinin yaptığı gibi. Motor yeni bir FUSE işlemine ihtiyaç duyarsa, onu `main` içindeki `fuse_operations` tablosuna ekleyin.
4. Crash testlerine yeni bir rastgele eylem eklemek: onu `support.cpp` içindeki `Lane`'e ekleyin, iki lane testi de alır; önce bir `I` satırı, sonra bir sonuç satırı yazın. Çağrıları tek tek yapan testler için hem `crash_test.cpp` hem `power_test.cpp` içindeki `child` fonksiyonunu düzenleyin (bunlar kopyadır; eşit tutun). Bir snapshot'ın ya da compaction'ın yarı yolda rastlayabileceği bir eylem `walk_test.cpp` içindeki `Model`'e de girer.
5. Benchmark aşaması eklemek: `Kura/benchmarks/store_bench.cpp` içinde adımı `on_threads` için bir lambda olarak yazın, sonra sonucunu `main` sonunda basın. `put_many` ve `read_many` fonksiyonlarını yeniden kullanın.
