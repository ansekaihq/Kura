# Kura deposuna katkı

İngilizce: [CONTRIBUTING.md](CONTRIBUTING.md). Yardımın için teşekkürler.

Bu depo Ansekai'nin nesne deposu: Tsunagi üzerinde, nesneleri diskte kovalarda günlük, parçalı yükleme ve depoyu takip yoluyla tutan C++23 kitaplığı.

Kura Apache 2.0'dır, bkz. `LICENSE` ve `NOTICE`. İlk pull request'inde Ansekai'nin CLA'sını imzala, bkz. [CLA.md](https://github.com/ansekaihq/Ansekai/blob/main/CLA.md).

## Kurulum

Linux, C++23 derleyici, CMake ve liburing. Tsunagi, çalışma alanındaki düzende olduğu gibi Kura'nın yanında (`../Tsunagi`) bulunur.

## Derleme

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
`-DKURA_SANITIZE=ON` address ve undefined behavior sanitizer'larıyla, `-DCMAKE_CXX_FLAGS=-fsanitize=thread` thread sanitizer ile derler. Thread'lere ya da kilide dokunan bir değişiklik ikincisiyle de çalıştırılmalıdır.

## Test

```sh
ctest --test-dir build --output-on-failure
./build/store_bench <an empty folder on the disk to measure> [threads]   # benchmark of a real disk, never runs by itself
```
The tests include a power cut file system that fails an fsync like Linux; a change to the log or to recovery needs a test around it.

## Kod stili

Tsunagi ile aynı kurallar, `me/STYLE.MD` içinde: `PascalCase` tipler, `snake_case` fonksiyon ve değişkenler, `snake_case_` üyeler, `PascalCase` `enum class` değerleri, küçük harf namespace `kura`, `kPascalCase` sabitler, `BÜYÜK_HARF` makrolar. Başlıklar yalnızca gerekeni include eder. Yorumlar nedenini söyleyen düz İngilizce cümlelerdir. Kilit altında callback çağrılmaz.

## Yeni özellik nasıl eklenir

Herkese açık başlıklar `include/` içinde, kod `src/` içinde, her değişiklik için `tests/` içinde test (hatalar günlükte, kurtarmada ve diskte saklanır, arızaları da test et). Kıyaslama `benchmarks/` içine girer.

## Commit mesajları

`me/COMMIT.MD` türleri sıralar (`feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `build`, `ci`, `chore`). Mesaj `tür: yapılan iş`, geçmiş zaman, küçük harf. Örnek: `fix: wrote a record of the log again when the disk had no room`. Mesajı İngilizce yaz. Değişikliğini küçük adımlarla commit et, her commit'te tek fikir olsun.

## Pull request kontrol listesi

- [ ] Derleniyor ve yukarıdaki testler geçiyor (yeni davranış veya düzeltme için test ekle).
- [ ] Yukarıdaki stil kurallarına uyuldu, başlıklar ve dosyalar yalnızca gerekeni include ediyor.
- [ ] Changelog'da `Unreleased` altına bir satır eklendi.
- [ ] Değiştirdiğin modülün rehber sayfası güncellendi (aşağıya bak).
- [ ] Hiçbir sürüm numarası değişmedi, etiket atılmadı.
- [ ] Güvenlik etkisi düşünüldü, bkz. [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (Ansekai deposunda).
- [ ] Commit mesajları yukarıdaki stile uyuyor.

## Changelog

Her değişiklik [CHANGELOG.md](CHANGELOG.md) içinde `## Unreleased` altına bir satır ekler (başlık yoksa en üste oluştur).

**Kendi başına sürüm yükseltme veya etiket atma.** Sürümleri bakımcı yükseltir ve Unreleased satırlarını yeni bir sürüm bölümünde birleştirir. `package.json`, `CMakeLists.txt` ve benzeri dosyalardaki sürüm numaralarına dokunma.

## Rehber ve nasıl güncellenir

Bu deponun okuma rehberi `guide/` altındadır: bir giriş sayfası ([guide/README.tr.md](guide/README.tr.md)), `guide/en/<modül>/` altında modül başına bir klasör ve `guide/tr/<modül>/` altında Türkçe ikizi, ayrıca her modülün kaynağının yanında `ARCHITECTURE.md` / `ARCHITECTURE.tr.md`. Bir modülü değiştirirsen rehber sayfasını ve mimari dosyasını aynı pull request içinde güncelle, elinden geliyorsa iki dilde (yalnızca birini yazarsan pull request'te belirt). Sade stili koru: nedir, kim kullanır, nereye bakılır, nerede ısırır. Her göreli bağlantının hâlâ bir dosyayı gösterdiğini kontrol et.

## Güvenlik

Tehdit modeli [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (Ansekai deposunda) içindedir. Güvenlik sorununu herkese açık issue'da değil, Ansekai deposundaki `SECURITY.md` içindeki e-postaya özel olarak bildir.
