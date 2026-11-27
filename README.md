# PS5DL — PS5 Hızlı İndirme Yöneticisi & PKG Kurucu

[![Build PS5DL](https://github.com/kursadrrr/ps5dl/actions/workflows/build.yml/badge.svg)](https://github.com/kursadrrr/ps5dl/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

> **Language:** **Türkçe** | [English](README.en.md)

**PS5DL**, jailbreak yapılmış **PlayStation 5 / PS5 Pro** konsolları için C ile sıfırdan yazılmış, tek dosya (`.elf`) halinde çalışan **yerel çok bağlantılı HTTP/HTTPS indirme yöneticisi** ve **dahili PKG kurucu** payload'ıdır.

Harici bir PC uygulamasına, FTP aktarımına veya USB kopyalamaya ihtiyaç duymadan; telefon, tablet veya bilgisayar tarayıcısından `http://<PS5_IP>:8787` adresine girerek dosyaları doğrudan PS5'in kendi diski veya harici USB'sine yüksek hızda indirebilir ve indirilen `.pkg` paketlerini **tek tıkla** kurabilirsiniz.

---

## Özellikler

- **Çok Bağlantılı Hızlı İndirme (1–16 Parça):** HTTP Range desteğiyle dosyaları paralel parçalara bölerek indirir, 256 KiB tamponlu `pwrite()` ile doğrudan `.part` dosyasına yazar — **birleştirme (merge) beklemesi yoktur**.
- **Duraklat / Devam Et & Kaldığı Yerden Kurtarma:** İndirme kuyruğu ve parça ofsetleri `/data/ps5dl/state.dat` dosyasına periyodik olarak kaydedilir; konsol yeniden başlasa veya bağlantı kopsa bile kaldığı byte'tan devam eder.
- **Otomatik Ağ Değişimi & Uyku Modu Toparlanması (`net_watchdog`):**
  - Wi-Fi ↔ Ethernet geçişinde, modem/router değiştiğinde veya Uyku Modundan (Rest Mode) uyanıldığında yeni IP'yi 2 saniye içinde algılar.
  - PS5 DNS önbelleğini (`sceNetClearDnsCache`) temizler, HTTP sunucusunu yeniden bağlar, TV ekranında yeni URL'yi bildirim olarak gösterir ve ağ hatasına düşen indirmeleri otomatik devam ettirir.
- **Dahili PS4 & PS5 `.pkg` Kurucu:**
  - PS4 (`\x7FCNT`) ve PS5 (`\x7FFIH` / `\x7FLIH`) paket imzalarını ve Content ID'yi otomatik doğrular.
  - `libSceAppInstUtil.sprx` kütüphanesini tembel yükleme (`dlopen`/`dlsym`) ile kullanır ve yerleşik HTTP/1.1 `keep-alive` loopback akışı (`/pkgstream/`) üzerinden PS5'in kendi sistem yükleyicisine (~300+ MB/s yerel disk hızında) besler.
  - Web arayüzünde canlı yüzde, kopyalanan boyut ve Türkçe hata açıklamaları gösterir.
- **Tek Dosya, Sıfır Harici Bağımlılık:** Web arayüzü (`index.html`), thread-safe statik `mbedTLS 3.6.0`, statik `libcurl 8.18.0` ve Mozilla CA kök sertifika paketi tek bir **~1.3 MB** `ps5dl.elf` içine gömülüdür.
- **Modern Koyu Web Arayüzü:** Çoklu URL yapıştırma, özel HTTP header / Cookie desteği, depolama çubukları (`/data`, `/mnt/usb0`, `/mnt/ext0`), dosya yöneticisi (listele / kur / sil) ve canlı log sekmesi.

---

## Gereksinimler

- Jailbreak yapılmış **PlayStation 5** veya **PS5 Pro** (`elfldr` veya **Payload Manager / `pldmgr`** aktif olmalı)
- PS5 ve kontrol edeceğiniz cihazın (PC/telefon) aynı yerel ağda (LAN/Wi-Fi) olması
- *(İsteğe bağlı)* `.pkg` kurulumu için konsolunuzda `kstuff` / uygun sistem ortamının aktif olması

---

## Detaylı Kurulum Rehberi

Öncelikle [**Releases**](https://github.com/kursadrrr/ps5dl/releases/latest) sayfasından hazır derlenmiş **`ps5dl.elf`** dosyasını indirin (veya aşağıdaki [Kaynak Koddan Derleme](#kaynak-koddan-derleme) adımlarıyla kendiniz derleyin).

### Yöntem 1 (Önerilen): Payload Manager (`pldmgr`) ile Kurulum

Konsolunuzda `pldmgr` (genellikle `http://<PS5_IP>:8084`) kuruluysa PS5DL'yi kalıcı olarak ekleyip her jailbreak'te otomatik başlatabilirsiniz.

#### A) Web Arayüzünden Tek Tıkla Yükleme
1. Tarayıcınızdan **`http://<PS5_IP>:8084`** adresini açın.
2. **Upload / Local Payload** bölümünden indirdiğiniz **`ps5dl.elf`** dosyasını seçip yükleyin.
3. Yüklenen **`ps5dl`** satırının yanındaki **Load / Run** butonuna basın.
4. PS5 ekranında şu bildirim çıkacaktır:
   > `PS5DL v1.1.2 hazır -> http://<PS5_IP>:8787`

#### B) FTP ile Manuel Kurulum (İleri Düzey)
PS5'te `ftpsrv` (`port 2121`) çalışıyorsa:
1. `/data/pldmgr/payloads/local/ps5dl/` klasörünü oluşturun.
2. `ps5dl.elf` dosyasını bu klasöre yükleyin:
   ```text
   /data/pldmgr/payloads/local/ps5dl/ps5dl.elf
   ```
3. Aynı klasöre `meta.json` dosyasını ekleyin:
   ```json
   {
     "schema": 2,
     "kind": "local",
     "filename": "ps5dl.elf",
     "installed_at": "2026-11-27T00:00:00+0000",
     "origin": "web_upload",
     "origin_detail": "kursadrrr/ps5dl"
   }
   ```
4. `http://<PS5_IP>:8084` üzerinden `local/ps5dl` payload'ını çalıştırın.

#### C) Her Açılışta Otomatik Başlatma (`autoload.txt`)
Jailbreak yaptıktan sonra PS5DL'nin kendiliğinden açılması için FTP ile `/data/pldmgr/autoload.txt` dosyasını açıp en sona şu iki satırı ekleyin:

```text
!2000
local/ps5dl
```

> **İpucu:** PS5DL yeni bir kopya başlatıldığında `/data/ps5dl/ps5dl.pid` üzerinden eski süreci temizleyip port `8787`'yi devralır; çakışma yapmaz.

---

### Yöntem 2: Bilgisayardan Doğrudan Gönderme (`elfldr` — Port 9021)

Payload Manager kullanmıyorsanız `ps5dl.elf` dosyasını doğrudan `elfldr` portuna (`9021`) gönderebilirsiniz:

- **macOS / Linux (`socat`):**
  ```bash
  socat -t 99999999 - TCP:<PS5_IP>:9021 < ps5dl.elf
  ```
- **macOS / Linux (`nc`):**
  ```bash
  nc -q 0 <PS5_IP> 9021 < ps5dl.elf
  ```
- **Windows (PowerShell):**
  ```powershell
  $bytes = [System.IO.File]::ReadAllBytes("ps5dl.elf")
  $client = New-Object System.Net.Sockets.TcpClient("<PS5_IP>", 9021)
  $stream = $client.GetStream()
  $stream.Write($bytes, 0, $bytes.Length)
  $stream.Close(); $client.Close()
  ```

Gönderimden 1–2 saniye sonra TV'de bildirim görünür ve web arayüzü açılır.

---

## Kullanım Rehberi

### 1. Web Arayüzüne Erişim
Aynı ağdaki herhangi bir tarayıcıdan (telefon, bilgisayar, tablet):
```text
http://<PS5_IP>:8787
```

### 2. İndirme Ekleme
- **URL kutusuna** bir veya birden fazla (her satıra bir link) doğrudan HTTP/HTTPS indirme adresi yapıştırın.
- **Bağlantı Sayısı (`1–16`):** Varsayılan `8`'dir. Sunucu HTTP Range desteklemiyorsa PS5DL otomatik olarak tek bağlantıya düşer.
- **Hedef Klasör:**
  - `/data/homebrew` *(varsayılan dahili SSD)*
  - `/data/ps5dl` veya `/data/...`
  - `/mnt/usb0`, `/mnt/usb1`, ... *(harici USB bellek/disk)*
  - `/mnt/ext0`, ... *(harici depolama)*
- **Gelişmiş Seçenekler:** Özel dosya adı, `Cookie:` / `Authorization:` / `User-Agent:` gibi özel HTTP başlıkları ve gerekirse öz-imzalı sertifikalar için *SSL Doğrulamasını Atla* seçeneği.

### 3. `.pkg` Kurulumu
1. İndirme tamamlandığında **İndirmeler** sekmesinde veya **Dosyalar** sekmesinde `.pkg` dosyasının yanındaki **`Kur (.pkg)`** butonuna tıklayın.
2. PS5DL paket başlığını doğrular, yerel loopback üzerinden PS5'in sistem yükleyicisine (`libSceAppInstUtil.sprx`) teslim eder.
3. Kurulum ilerlemesini hem **PS5 TV ekranındaki bildirimlerden** hem de **PS5DL Web arayüzünün üst kısmındaki canlı ilerleme çubuğundan** takip edebilirsiniz.
4. Kurulum bittiğinde isterseniz **Dosyalar** sekmesinden kaynak `.pkg` dosyasını silip disk alanı açabilirsiniz.

> **Önemli:** Büyük bir `.pkg` kurulumu sürerken PS5DL'yi kapatmayın veya yeniden başlatmayın; çünkü sistem yükleyici dosyayı PS5DL'nin yerel `/pkgstream/` uç noktasından anlık olarak okur.

### 4. Ağ Değişimi ve Uyku Modu
- İndirme sırasında PS5'i Wi-Fi'den kablolu bağlantıya veya başka bir modeme geçirirseniz hiçbir şey yapmanıza gerek yoktur.
- PS5DL arka plandaki ağ bekçisi (`net_watchdog`) ile yeni IP'yi algılar, DNS önbelleğini temizler, port `8787`'yi yeni arayüze bağlar ve TV ekranında yeni web adresini gösterir.
- Bağlantı kopması yüzünden duran indirmeler birkaç saniye içinde otomatik olarak kaldığı yerden devam eder.

---

## REST API Referansı

PS5DL arayüzü tamamen standart HTTP/JSON API üzerinde çalışır; kendi otomasyonlarınızdan da kullanabilirsiniz:

| Metot | Uç Nokta | Açıklama |
| --- | --- | --- |
| `GET` | `/` | Gömülü Web Arayüzü |
| `GET` | `/api/status` | Sürüm, yerel IP, depolama durumu, indirme listesi ve canlı PKG kurulum durumu |
| `GET` | `/api/files?dir=/data/homebrew` | İzin verilen dizindeki dosyaları listeler |
| `GET` | `/api/logs` | Son uygulama loglarını döndürür |
| `POST` | `/api/add` | Yeni indirme ekler (`url`, `dest_dir`, `filename`, `connections`, `headers`, `skip_ssl`) |
| `POST` | `/api/pause` | İndirmeyi duraklatır (`{"id": 1}`) |
| `POST` | `/api/resume` | İndirmeyi devam ettirir (`{"id": 1}`) |
| `POST` | `/api/cancel` | İndirmeyi iptal eder (`{"id": 1, "delete_files": true}`) |
| `POST` | `/api/remove` | Tamamlanmış/iptal edilmiş kaydı listeden kaldırır (`{"id": 1}`) |
| `POST` | `/api/clear_done` | Tüm tamamlanan işleri listeden temizler |
| `POST` | `/api/files/delete` | İzin verilen dizindeki bir dosyayı siler (`{"path": "..."}`) |
| `POST` | `/api/install_pkg` | Yerel `.pkg` kurulumunu başlatır (`{"path": "/data/homebrew/app.pkg"}`) |
| `POST` | `/api/install_pkg_clear` | Bitmiş/hatalı PKG kurulum durum banner'ını temizler |
| `POST` | `/api/shutdown` | PS5DL arka plan servisini temiz şekilde kapatır |

---

## Kaynak Koddan Derleme

### Önkoşullar
- **macOS (Apple Silicon / Intel):**
  ```bash
  brew install llvm@18 python3 curl
  ```
- **Ubuntu / Debian:**
  ```bash
  sudo apt-get update
  sudo apt-get install -y clang-18 lld-18 llvm-18 build-essential make python3 curl unzip bzip2 xz-utils libcurl4-openssl-dev
  ```

### Tek Komutla Tam Derleme (Önerilen)
`scripts/build_deps.sh` betiği `ps5-payload-sdk v0.50`, thread-safe `mbedTLS 3.6.0` (`MBEDTLS_THREADING_C` + `MBEDTLS_THREADING_PTHREAD`), statik `libcurl 8.18.0` ve Mozilla CA kök sertifika paketini otomatik indirip derler ve `ps5dl.elf` dosyasını üretir:

```bash
git clone https://github.com/kursadrrr/ps5dl.git
cd ps5dl
chmod +x scripts/build_deps.sh
./scripts/build_deps.sh
```

> **Not:** `mbedTLS` derlenirken `MBEDTLS_THREADING_C` ve `MBEDTLS_THREADING_PTHREAD` makrolarının aktif olması **kritiktir**; aksi halde 8–16 eşzamanlı HTTPS iş parçacığı ortak `psa_crypto` / `ctr_drbg` bağlamında çökebilir. `scripts/build_deps.sh` bunu otomatik olarak yapılandırır.

### Bağımlılıklar Hazırsa Hızlı Tekrar Derleme
```bash
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
make clean && make ps5
```

### PC / macOS Üzerinde Yerel Test (`make host`)
Web arayüzünü ve çok bağlantılı indirme motorunu PS5 olmadan doğrudan bilgisayarınızda test edebilirsiniz:

```bash
make host
./ps5dl_host /tmp/ps5dl-data /tmp/ps5dl-downloads 8787
# Tarayıcıdan açın: http://127.0.0.1:8787
```

---

## Proje Yapısı

```text
.
├── Makefile                    # PS5 (prospero-clang) ve yerel host derleme hedefleri
├── include/
│   └── ps5dl.h                 # Veri yapıları, sabitler ve modül arayüzleri
├── src/
│   ├── main.c                  # Yaşam döngüsü, PID yönetimi, SIGCONT ve ağ bekçisi
│   ├── downloader.c            # Çok bağlantılı libcurl Range motoru + state.dat kalıcılığı
│   ├── http_server.c           # POSIX HTTP/1.1 sunucusu, REST API ve keep-alive /pkgstream/
│   ├── pkg_installer.c         # PS4/PS5 PKG başlık doğrulayıcı ve SceAppInstUtil köprüsü
│   ├── notify.c                # PS5 TV bildirimleri, yerel IP tespiti, DNS temizleme, log
│   └── json_util.c             # JSON ayrıştırıcı/kaçış, URL decode, yol güvenlik kontrolleri
├── web/
│   └── index.html              # Tek dosyalık gömülü koyu tema Web arayüzü
├── tools/
│   └── gen_asset.py            # index.html ve ca-bundle.crt dosyalarını C dizisine çevirir
└── scripts/
    └── build_deps.sh           # SDK + thread-safe mbedTLS + libcurl + ps5dl.elf derleme betiği
```

---

## Sorun Giderme

- **Web arayüzüne (`:8787`) ulaşılamıyor:**
  - PS5'in güncel IP adresini *Ayarlar → Ağ → Bağlantı Durumu* ekranından doğrulayın.
  - Bilgisayarınızda veya router'da aktif bir **VPN** varsa yerel ağ trafiğinin (`192.168.x.x`) veya PS5 IP'sinin VPN dışına alındığından emin olun.
- **PKG kurulumu `0x80A30002` / `0x80B21104` hatası veriyor:**
  - Dahili diskte yeterli boş alan yoktur (kurulum sırasında `.pkg` boyutuna ek olarak kurulu boyut kadar boş alan gerekir).
- **HTTPS indirmede sertifika hatası alınıyor:**
  - PS5 sistem saat/tarihinin doğru olduğundan emin olun veya indirme formundaki *SSL Doğrulamasını Atla* seçeneğini işaretleyin.
- **Loglara bakmak için:**
  - Web arayüzündeki **Loglar** sekmesini açabilir veya FTP üzerinden `/data/ps5dl/ps5dl.log` dosyasını inceleyebilirsiniz.

---

## Yasal Uyarı & Lisans

Bu yazılım yalnızca **açık kaynak homebrew geliştirme, ağ dosya yönetimi ve yasal olarak sahip olunan paketlerin yönetimi** amacıyla geliştirilmiştir. Telif hakkıyla korunan içeriklerin izinsiz indirilmesini veya paylaşılmasını desteklemez.

[MIT Lisansı](LICENSE) altında lisanslanmıştır.
