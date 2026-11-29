# Telemetry IPC Lab

[English README](README.en.md)

Bir tüketici ölçüm akışına yetişemediğinde, üretimi yavaşlatmak ile kuyruktaki eski ölçümleri atmak arasında nasıl bir fark oluşur? Bu laboratuvar, iki C++17 sürecini bir anonim işletim sistemi pipe’ı üzerinden bağlar ve iki politikayı aynı planlı iş yüküyle karşılaştırır.

## Hızlı başlangıç

C++17 derleyicisi, CMake 3.20+ ve Python 3.9+ gerekir. Deney ve testler Python standart kütüphanesini kullanır.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
python3 benchmark.py --binary build/telemetry_ipc --output reports/local/benchmark.json
```

Windows’ta Visual Studio CMake üreteciyle `python benchmark.py --binary build/Release/telemetry_ipc.exe` kullan. `--profile baseline` veya `--profile overload` ile tek senaryo seçilebilir. `--repeats` politika başına tekrar sayısını, `--timeout` ise bir koşunun saniye cinsinden sınırını belirler.

## Mimari

```mermaid
flowchart LR
    subgraph P[Üretici süreci]
        G[Örnek üretici] --> Q[Sınırlı halka tampon]
        Q --> W[Pipe yazıcısı]
    end
    W --> OS[İşletim sistemi pipe tamponu]
    OS --> C[Tüketici süreci]
    P -. Üretici sayaçları .-> R[Python benchmark çalıştırıcısı]
    C -. Tüketici metrikleri .-> R
```

Python iki süreci başlatır, dosya tanıtıcılarını bağlar ve raporu birleştirir. Ölçüm kayıtları bir süreçten diğerine doğrudan pipe üzerinden gider. Üreticide bir thread örnek üretir, diğer thread pipe’a yazar. Pipe dolunca yazıcı bekler ve üretici tarafındaki halka tampon dolabilir. Linux’ta pipe bir bayt akışıdır. Uygulama parçalı okumaları birleştirir ve eksik kaydı hata olarak raporlar. [Linux pipe kılavuzu](https://man7.org/linux/man-pages/man7/pipe.7.html)

| Politika | Üretici tamponu dolduğunda |
| --- | --- |
| `block` | Yeni kaydı alan açılana kadar bekletir. |
| `drop-oldest` | Tampondaki en eski kaydı çıkarıp yeni kaydı kabul eder. Pipe’a verilmiş kayıtlar sırayla ilerler. |

Her kayıt 64 bayttır. İlk 24 bayt küçük uçlu sıra numarası, örnekleme zamanı ve planlanan zamanı içerir. Son 40 bayt deterministik sentetik yük içerir. Tüketici sıra, sınırlar ve yükü doğrular. Benchmark, tüketicideki sıra boşluklarını üreticinin düşürme sayısıyla karşılaştırır.

## Deney tasarımı

| Profil | Kayıt sayısı | Halka tampon | Planlanan üretim aralığı | Yapay işlem beklemesi |
| --- | ---: | ---: | ---: | ---: |
| `baseline` | 600 | 32 | 2.000 µs | 200 µs |
| `overload` | 2.400 | 32 | 150 µs | 700 µs |

- **Tamamlanma gecikmesi.** Gerçek örnekleme anından tüketicide yapay işlem bittikten sonraki ana kadar geçen süre. p50, p95 ve p99, teslim edilen kayıtlar üzerinde hesaplanır.
- **Planlanan zamandan tamamlanmaya p95.** Üretici beklediğinde planın gerisinde kalmayı da hesaba katar. Düşürülen kayıtlar için tamamlanma süresi ölçülemez.
- **İş hacmi ve kayıp.** İş hacmi, üretim başlangıcından son teslim edilen işin tamamlanmasına kadar geçen süredeki saniye başına teslimattır. Kayıp, düşürülen kayıt sayısının toplam üretilen kayda oranıdır.
- **Tampon davranışı.** Rapor en yüksek doluluğu, bekleyen `push` sayısını ve bunların toplam bekleme süresini verir.

Varsayılan deney üç tekrar alır ve politika sırasını tekrarlar arasında değiştirir. JSON dosyası her koşunun ölçümlerini ve koşular arası medyanları içerir. Yüzdelikler en yakın sıra yöntemiyle hesaplanır.

## Referans sonuçlar

Windows 11 x64 üzerinde Zig 0.15.2 ile derlenen sürümde alınan üç koşunun medyanları aşağıdadır. [Ham koşular ve ortam bilgileri](reports/windows-reference.json)

| Profil | Politika | Teslim edilen | Kayıp | Kayıt/sn | Tamamlanma p95 | Planlanan zamandan p95 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `baseline` | `block` | 600 | %0,00 | 500,4 | 0,92 ms | 1,55 ms |
| `baseline` | `drop-oldest` | 600 | %0,00 | 500,4 | 0,99 ms | 1,69 ms |
| `overload` | `block` | 2.400 | %0,00 | 813,3 | 135,58 ms | 2.454,46 ms |
| `overload` | `drop-oldest` | 386 | %83,92 | 802,8 | 100,01 ms | 100,26 ms |

Aşırı yükte `block` tüm kayıtları teslim etti. Üreticinin planın gerisinde kalması, `block` için iki p95 ölçümü arasındaki farkı açıklıyor. `drop-oldest` ile teslim edilen kayıtlar daha erken tamamlandı ve kayıtların %83,92’si düşürüldü. Gecikme ile kayıp oranını birlikte okumak gerekir, çünkü p95 yalnızca teslim edilen kayıtları kapsar.

## Testler ve depo yapısı

| Dosya | İçerik |
| --- | --- |
| [src/telemetry.cpp](src/telemetry.cpp) | Kodlama, sınırlı tampon, üretici ve tüketici |
| [benchmark.py](benchmark.py) | Süreçleri bağlama, sayaçları uzlaştırma ve JSON raporu |
| [tests/test_ipc.py](tests/test_ipc.py) | Kayıp, sıra, eksik veya bozuk kayıt, tek kayıt ve kapalı pipe senaryoları |
| [CI iş akışı](.github/workflows/ci.yml) | Ubuntu ve Windows için derleme ve entegrasyon testleri |

## Sınırlamalar

Uyku süreleri hedef değerlerdir. Gerçek zamanlama işletim sistemine, makine yüküne, thread zamanlamasına ve pipe kapasitesine bağlıdır. Pipe’ın kendi tamponu, 32 kayıtlık uygulama tamponundan ayrıdır. `drop-oldest` yalnızca uygulama tamponuna müdahale eder. Ölçüm tek makinede, iki süreçte ve ortak monoton saatle yapılır. Sonuçlar sentetik iş yükü için geçerlidir.

Windows sürümü, sistem desteklediğinde yüksek çözünürlüklü bekleme zamanlayıcısı kullanır. Linux sürümünde standart C++ beklemesi kullanılır. [Windows zamanlayıcı belgeleri](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-createwaitabletimerexw)

## Lisans

[MIT Lisansı](LICENSE)
