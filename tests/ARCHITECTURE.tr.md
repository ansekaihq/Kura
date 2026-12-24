# Kura testleri ve benchmark mimarisi

Kura, Ansekai'nin nesne deposudur; Tsunagi (io_uring motoru; `Loop` tek bir olay döngüsü thread'i) üzerine kuruludur. Bu belge testlerin nasıl kurulduğunu anlatır. Fonksiyon bazında ayrıntı: [guide/tr/kura-tests/part-1.md](../guide/tr/kura-tests/part-1.md). Dizin: [README](../guide/tr/kura-tests/README.md). İngilizce: [ARCHITECTURE.md](ARCHITECTURE.md).

## Parçalar ve birbirleriyle konuşmaları

```
 CTest
  |-- checksum_test --\
  |-- store_test ------\
  |-- walk_test, record_test
  |-- crash_test -------+--> support.cpp (main, kayıt listesi, TempFolder, yardımcılar) --> libkura --> Tsunagi Loop
  |-- disk_full_test --/
  '-- power_test (yalnızca fuse3 varsa) --> powercut_fs (FUSE süreci) başlatır --> state klasörü
store_bench (ayrı hedef, elle çalışır) --> libkura
```

- Her test dosyası ile `support.cpp` birlikte tek bir çalıştırılabilir dosya olur (CMake fonksiyonu `kura_add_test`). `KURA_TEST`, fonksiyonları statik başlatma sırasında `support.cpp` içindeki fonksiyon-içi statik listeye kaydeder. `main` onları sırayla çalıştırır.
- Testler açık API'yi (`kura/kura.hpp`) kullanır; ek olarak `../src` include yolu ile özel header'lara erişir: `checksum.hpp` (`crc32c`, `Sha256`, `to_hex`), `engine.hpp` ile testlerin kancaları (`failing_syncs` sıradaki fsync'leri bozar, `room_of_disk` boş yeri oynar, `log_tries` dolu bir diski bekleme süresini kısaltır, `before_step` nesnelerin üzerindeki bir gezintinin ortasında bir şey çalıştırır) ve dosyaları elle yazmak için `chunk.hpp` ile `encoding.hpp`.
- `power_test`, `powercut_fs` ile dosya sistemi üzerinden konuşur: `posix_spawn` ile mount eder, `mountpoint -q` ile bekler, `fusermount3 -u` ile ayırır.

## Ana veri akışları

Callback'ten düz koda:

```
test -> wait<V>(loop, call) -> call(callback) ; drive(loop, flag)
                                   loop.wait() + 1 ms Timer, callback bayrağı kaldırana kadar -> cevabı döndürür
```

Crash testi (süreç ölümü):

```
ebeveyn --fork--> çocuk: rastgele put/delete/compact/snapshot, pipe'a "I", sonra "P"/"D" satırları yazar
ebeveyn: uyur, SIGKILL, pipe'ı okur (yarım son satırı atar), depoyu yeniden açar, expected/unsure ile karşılaştırır
```

Lane testleri (`support.cpp` içindeki `run_lanes` ve `LaneBook`, `crash_test` ve `power_test` kullanır): her an havada 12 çağrı, put'lar, silmeler ve parçalı upload'lar, aralarında snapshot ve compaction'lar; ebeveyn pipe'ı bir thread'de okur, öldürür, yeniden açar ve her anahtarı denetler.

Walk testi (bir snapshot'ın ya da compaction'ın ortasındaki değişiklikler):

```
before_step (motorun kancası, kilit boş) -> Model ile 60 rastgele değişiklik -> klasörü kopyala
son: canlı depo, yeniden açılan depo ve her kopya Model'in hatırladığını tutmalı
```

Power testi (elektrik kaybı):

```
ebeveyn powercut_fs(state, seed, point) mount eder
çocuk (fork) mount içinde bir depo kullanır; ebeveyn onu SIGKILL ile öldürür
ebeveyn cut_power: fusermount3 -u -> powercut_fs stop() -> cut() state klasörünü yeniden yazar
ebeveyn depoyu state klasöründen açar ve cevabı verilmiş her anahtarı kontrol eder
```

`powercut_fs` içinde:

```
write/truncate -> node.data + node.pending     (okuyan görür, disk görmez)
fsync(dosya)   -> pending, node.durable'a uygulanır   (fail_at. fsync'te EIO verir ve pending silinir)
fsyncdir(klasör) -> o klasörün adları live -> durable kopyalanır
cut()          -> yalnızca durable'daki adlar; her bekleyen yazma 1/2, her 4096'lık blok 3/4 şansla kalır
```

## Durum nerede yaşar

- Bellek: test kayıt listesi; her `Loop` ve depo; `powercut_fs` içinde `live`, `durable`, `handles` haritaları ve `Node` verisi (hepsi global, tek `std::mutex`).
- Dosyalar: `TempFolder`, `<base>/kura_XXXXXX` oluşturur (varsayılan `/tmp`) ve yıkıcısında siler (`abort` olursa silmez). `powercut_fs`'in state klasörünü `cut()` yeniden yazar. Depoda `data/*.seg`, `log/*.log` ve snapshot dosyaları vardır.
- Veritabanı: yok.
- Pipe: çocuktan ebeveyne `I`, `P`, `D`, `F` satırları.
- Süreç geneli: `disk_full_test`, `RLIMIT_FSIZE` değiştirir ve `SIGXFSZ`'i yok sayar.

## Thread'ler ve kilitler

- Bir test thread'i kendi `Loop`'unu sürer. `many_loops_write_at_once` ve `a_loop_that_stops_leaves_no_one_waiting`, tek depo üzerinde her biri kendi `Loop`'lu birkaç thread başlatır (depo thread-safe, group commit var).
- `drive` içindeki timer şunun için var: başka bir loop'tan gelen post, loop'u uyanık tutmaz.
- `powercut_fs`: her işlem tek bir mutex üzerinde `std::scoped_lock` tutar; ayrıca `-s` (tek thread) ile çalışır.
- `store_bench`: her loop için bir `std::jthread`; `workers.clear()` hepsini bekler.

## Nasıl bozulur ve nasıl toparlanır

- Başarısız `KURA_CHECK`, `std::abort()` çağırır: program durur, sonraki testler çalışmaz, geçici klasör kalır.
- Takılma bir hatadır: ayıklarken `KURA_WATCHDOG=n` (`alarm`) kullan; CTest 300 sn'de öldürür.
- `power_test`, `fusermount3 -u` komutunu en fazla 200 kez dener ve mount için yaklaşık 4 sn bekler.
- Testler Kura'nın toparlanma kurallarını denetler: yırtık log sonu atlanır, bozuk bir kaydın arkasındaki sağlam kayıtlar sayılır ve saklanır, iki log arasında eksik kayıtlar sayılır, log kaybolan segmenti onarır, bozulan bir bayt `Error::Corrupt` verir, dolu disk değişikliği tutup yeniden dener, başarısız fsync `Error::Io` verir ve snapshot yazılmaz.

## Güvenlik sınırları

Burada ağ ya da kullanıcı girdisi yok. Testler makineye güvenir: `/tmp` yazma izni, `power_test` için `/dev/fuse`, `fusermount3` ve `mountpoint` gerekir. `powercut_fs` normal kullanıcıyla çalışır, root gerekmez. `cut()` içinde state klasörünü silip yeniden yaratır; onu yalnızca atılabilir bir klasöre yönelt. Benchmark boş klasör bekler ve her hatada çıkar.

## Performans sınırları

- `store_test` ve diğerleri küçük chunk ve segment boyutları kullanır (`small()`: 64 KiB ve 1 MiB; crash testleri 32 KiB ve 512 KiB), sınırlar sık geçilsin diye.
- `/tmp` bellek olabilir; orada fsync bedavadır. `a_loop_that_stops_leaves_no_one_waiting` bu yüzden `TempFolder(".")` kullanır.
- `powercut_fs` içindeki `readdir` bütün haritayı tarar; test için yeterli.
- `store_bench`: thread başına 20000 küçük (4096 B) yazma, 64 uçuşta; 32 büyük (8 MiB) yazma, 4 uçuşta; okuma parçası 1 MiB; varsayılan 4 thread; `BENCH_NOSYNC` fsync'i kapatır.

## Nasıl test edilir

Bu modül zaten test takımının kendisidir. Dosyalar: `checksum_test.cpp` (CRC32C, SHA-256), `store_test.cpp` (kurallar, akış, aralıklar, upload'lar, yeniden başlatma, replica değişiklikleri, bozulma, compaction, thread'ler, fsync hatası, garip dosya adları), `walk_test.cpp` (snapshot ve compaction sırasındaki değişiklikler), `record_test.cpp` (hiçbir deponun yazmadığı kayıtlar, ortasından bozuk bir log), `crash_test.cpp` (`kill -9`), `disk_full_test.cpp` (`RLIMIT_FSIZE` ve yedek alan), `power_test.cpp` (elektrik kesintisi, başarısız fsync). Kendi başına test edilmez. `fuse3` yoksa `power_test` sessizce derlenmez; yani bir makine en önemli dayanıklılık testini atlayabilir.

## Nasıl eklenir ya da değiştirilir

1. Var olan ikiliye yeni test: `KURA_TEST(name) { ... }` ekle, `wait<>` ve `KURA_CHECK` kullan. CMake değişmez.
2. Yeni ikili: `support.hpp` kullanan yeni `.cpp` yaz, `kura_add_test(name file.cpp)` ekle. `main` yazma.
3. Sahte diske yeni hata: `powercut_fs.cpp` içinde durum ve env değişkeni ekle (`fail_at` gibi), ilgili FUSE fonksiyonunda uygula, `power_test.cpp` içinde `mount`'tan önce ayarla, sonra sil.
4. Yeni rastgele eylem: `support.cpp` içindeki `Lane`'e (iki lane testi de alır) ve `walk_test.cpp` içindeki `Model`'e ekle. Çağrıları tek tek yapan testler için `crash_test.cpp` ve `power_test.cpp` içindeki `child` fonksiyonunu düzenle (kopyalar, eşit tut). Önce `I` satırı, sonra sonuç satırı yaz, ayrıştırıcıya öğret.
5. Yeni benchmark aşaması: `store_bench.cpp` içinde `on_threads` için bir lambda yaz, `put_many` ve `read_many`'yi yeniden kullan.

Aklında olsun: `next_version` yalnızca artmalı; `a_segment_number_is_never_given_twice` ve `small_objects_survive_a_lost_segment` motor kurallarını kodlar, o kuralları değiştirmek onları bilerek bozar; `engine.hpp` ya da `checksum.hpp` taşınırsa testler kırılır.
