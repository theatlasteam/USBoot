<div align="center">
  <img src="assets/logo.svg" alt="USBoot Logo" width="132" height="132" />
  <h1>USBoot</h1>
  <p><strong>Загрузка Android 16 (LineageOS 23.2) без внутренней eMMC и спасение Xiaomi Redmi 5 Plus (<code>vince</code>)</strong></p>

  <p>
    <a href="https://github.com/theatlasteam/USBoot/releases/latest">
      <img src="https://img.shields.io/github/v/release/theatlasteam/USBoot?style=for-the-badge&color=6200EE&logo=github" alt="Release" />
    </a>
    <img src="https://img.shields.io/badge/Android-16%20(LineageOS%2023.2)-03DAC6?style=for-the-badge&logo=android&logoColor=000000" alt="Android 16" />
    <img src="https://img.shields.io/badge/Устройство-Redmi%205%20Plus%20(vince)-167C80?style=for-the-badge&logo=xiaomi&logoColor=white" alt="Device vince" />
    <img src="https://img.shields.io/badge/WebUI-Material%20Design%202-6200EE?style=for-the-badge&logo=materialdesign&logoColor=white" alt="Material Design 2" />
    <img src="https://img.shields.io/badge/Python-3.9%2B%20(Без%20зависимостей)-3776AB?style=for-the-badge&logo=python&logoColor=white" alt="Python 3" />
    <a href="LICENSE">
      <img src="https://img.shields.io/badge/Лицензия-MIT-2E7D32?style=for-the-badge" alt="MIT License" />
    </a>
  </p>

  <p>
    <a href="README.md">English</a> &bull; <strong>Русская версия</strong>
  </p>
</div>

---

USBoot возвращает к жизни **Xiaomi Redmi 5 Plus (`vince`)** с изношенной или заблокированной в режиме «только чтение» внутренней eMMC (`pre_eol_info: 0x03` / `life_time: 0x0b`, частая проблема чипов SK Hynix `HCG8a4`), позволяя загрузить **LineageOS 23.2 (Android 16)**:

| Режим | Носитель | Статус | Описание |
| :--- | :--- | :--- | :--- |
| **PC Stream** | `loop0` / `loop1` / `loop2` по USB RNDIS | **Проверено** | Полностью без диска — FUSE-стриминг с ПК (кэш 256 КБ) |
| **USB OTG** | Внешняя USB-флешка / SSD (`sda*`) | **Поддерживается** | Загрузка `/system`, `/vendor`, `/data` с OTG-накопителя |
| **microSD** | `mmcblk1p1` / `p2` / `p4` | **Экспериментально** | Встроено в `USBoot.img` (ещё не тестировалось на реальной SD-карте) |

> **Автономно или с ПК:** Если ваша eMMC на стадии `0x0a`/`0x0b` и ещё принимает запись, достаточно один раз прошить `USBoot.img` в раздел `boot` для полностью автономной загрузки с microSD. Если eMMC уже заблокирована в read-only (`0x03`), запуск выполняется через `fastboot boot USBoot.img` с ПК или другого телефона по USB-OTG.

Внутренние разделы `modem`, `dsp` и `persist` (`ro,noload`) монтируются автоматически только для чтения, поэтому родные Wi-Fi, Bluetooth, связь/IMEI, датчики и камера продолжают работать.

---

## Возможности

- **Сенсорное пре-init меню на LVGL (`usboot-ui/`)**: статический бинарник `aarch64-linux-musl` с LiveBoot-логами, настройкой USB RNDIS, динамическим `fstab.qcom` и автоматическим `tmpfs` на `/metadata` для `aconfigd` в Android 16.
- **Изоляция сетевого пространства имён (`CLONE_NEWNET`)**: переносит `rndis0`/`usb0` в отдельный netns, чтобы Android `netd` не мог оборвать USB-соединение во время загрузки.
- **Встроенный Root-шелл (`192.168.42.2:10811`)**: работает прямо в rootfs Android с правами `AID_LOG` для живого `logcat`, отладки и бэкапа разделов EFS/persist.
- **USBoot Studio (веб-интерфейс Material Design 2)**: сервер на стандартной библиотеке Python 3 (`usboot_webui.py`) без внешних зависимостей, официальный `material-components-web@14`, **русский и английский языки**, тёмная тема, живая телеметрия чтения/записи (МБ/с), просмотр логов kmsg/logcat, интерактивный root-шелл, кнопка `Fastboot Boot` и инспектор/бэкап внутренней eMMC.

---

## Быстрый старт (режим PC Stream)

### 1. Подготовьте образы
1. Скачайте `USBoot.img` со страницы **[GitHub Releases](https://github.com/theatlasteam/USBoot/releases/latest)** и положите в папку проекта.
2. Извлеките raw-образы `system.img` и `vendor.img` из ZIP-архива LineageOS для `vince` (через `brotli` + `sdat2img.py`).
3. Создайте пустой `userdata.img` прямо в **USBoot Studio** (кнопка **«Создать Userdata»**).

### 2. Запустите USBoot Studio (WebUI)
```bash
python3 usboot_webui.py
```
Откройте **`http://127.0.0.1:8080`** в браузере (переключатель **RU / EN** и тёмная тема находятся в верхней панели).

### 3. Загрузите телефон
1. Переведите Redmi 5 Plus в **Fastboot** (`Громкость вниз + Питание`) и нажмите **Fastboot Boot** в WebUI (или выполните `fastboot boot USBoot.img`).
2. В меню USBoot на экране телефона нажмите **`ENABLE USB NET (192.168.42.2)`**.
3. Настройте IP на USB RNDIS-интерфейсе ПК (WebUI покажет готовую команду для вашего интерфейса):
   - **Linux**: `sudo ip addr replace 192.168.42.1/24 dev usb0 && sudo ip link set usb0 up`
   - **Windows**: Сетевые подключения → Remote NDIS Compatible Device → IPv4 `192.168.42.1`, маска `255.255.255.0`.
4. Нажмите **«Запустить стрим»** в WebUI, затем выберите **`BOOT FROM PC STREAM`** на телефоне.

*(Если нужен только CLI без браузера: `python3 usboot_stream.py --system system.img --vendor vendor.img --userdata userdata.img`.)*

---

## Технические детали

Чтобы `user`-сборка Android 16 (`ro.debuggable=0`) стабильно загружалась через FUSE/USB без записи во внутреннюю eMMC, `USBoot.img` содержит два точечных ARM64-патча ядра:

- **SELinux Permissive** (`sel_write_enforce` @ `0x46e938`): оставляет ядро в permissive-режиме даже после вызова `security_setenforce(1)` из `/system/bin/init`.
- **Защита от `abort_fuse`** (`fuse_conn_abort_write` @ `0x3bc65c`): не даёт команде `vdc volume abort_fuse` при перезапусках `zygote` убить FUSE-монтирование PC Stream.
- **Записываемый `/metadata` (`tmpfs`)**: монтируется до `execve("/init.real")`, чтобы `SwitchRoot` перенёс его в корень Android до запуска `aconfigd`.

---

## Лицензия

MIT — см. файл [LICENSE](LICENSE).
