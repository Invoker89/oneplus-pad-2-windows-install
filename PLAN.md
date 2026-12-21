# OnePlus Pad 2 (caihong, OPD2403, SM8650) — Windows on ARM bring-up

Статус: начальная разведка (2026-12-21). Цель — **Windows 11 ARM64** на планшете.

**Проект:** `Invoker89/oneplus-pad-2-windows-install` (публичный репозиторий-инструкция, по аналогии с `oneplus-pad-2-kali-install`).
Описание: «Windows 11 ARM64 на OnePlus Pad 2 (OPD2403 / caihong, SM8650) с внешнего USB-C SSD: UEFI, ACPI, драйверы, инструкция, сборка в GitHub Actions и скрипты».
Локальная рабочая папка: `pad2-woa/`. Тег релиза артефактов: `pad2-woa-artifacts`. В репозиторий не попадают бэкапы, OTA, блобы и per-unit данные.
Windows 10 x64 и Windows 7 на ARM64 невозможны; Windows 10 ARM64 — EOL и не цель.

## Решение по цели (2026-12-21)

**Основная цель — Вариант B: Windows 11 ARM64 на внешнем USB-C SSD.**
Внутренние разделы (Android, Kali, GPT) не трогаем. Требует USB-C OTG host в UEFI
(DWC3 host/xHCI, роль-переключение UCSI/ADSP, VBUS/PD-хаб) и загрузки Windows с внешнего SSD.

**Доп. цель (позже) — Вариант A: Windows 11 ARM64 на внутреннем UFS** рядом с Android и Kali.
Потребует переразметки GPT (Android + Kali + Windows 11) после полного бэкапа.

Есть внешний SSD ~119 GiB под Вариант B. Планируемая разметка SSD (GPT):
ESP FAT32 512 MiB + MSR 16 MiB + NTFS под Windows ~110 GiB (+ небольшой запас/over-provisioning).
Windows на SSD можно подготовить офлайн на ПК (wimlib/DISM: применить ARM64 WIM + создать BCD/ESP),
не требуя установки с WinPE на планшете; UEFI планшета должен лишь увидеть SSD по USB и загрузить `\EFI\Microsoft\Boot\bootmgfw.efi`.
Для работы SSD + зарядки нужен USB-C хаб с PD; проверить, на какой скорости (USB2/USB3) виден SSD.

### Состояние SSD (2026-12-21)

- Netac MobileDataStar 128 ГБ (119.2 GiB), UAS.
- Отформатирован в GPT: `sdg1` ESP 512 MiB FAT32 (`ESP`), `sdg2` MSR 16 MiB, `sdg3` NTFS 118.7 GiB (`Windows`).
- **Напрямую в USB-C планшета:** USB 3.1 Gen 2x1 SuperSpeed Plus, 10 Гбит/с; чтение ~405 МБ/с, запись ~345 МБ/с.
- **Через USB2-хаб с PD:** 480 Мбит/с, ~39 МБ/с, но планшет одновременно заряжается (`power_role=sink`).
  Для финальной работы нужен USB3-хаб с PD (10 Гбит/с) либо прямое подключение (без подзарядки).
- Вывод: USB-C host на планшете в Linux работает на 10 Гбит/с и с PD-хабом; для UEFI нужно повторить это в Mu/Shelf.

### Практическая цель (MVP) и честные ограничения

Сценарий: воткнул SSD (через USB-C хаб с PD) → включил планшет → в UEFI-меню выбрал Windows → Windows 11 ARM64
стартует с SSD, клавиатура/мышь через USB, файлы на SSD. Без ПК для запуска — после интеграции загрузки Windows
в UEFI в `boot_a`; на время bring-up используется `fastboot boot` с ПК.

Ограничения на момент первого запуска (реалистично):
- Нет GPU-драйвера Adreno 750 → рабочий стол рисуется CPU через GOP-фреймбуфер, без 3D-ускорения.
- Wi-Fi WCN7850 — отдельная работа (порт драйвера); на первый запуск сеть можно получить через USB Ethernet/тезер телефона.
- Тач NT36532 — свой драйвер (аналог rm9hid); на первый запуск — USB-клавиатура/мышь.
- Звук/камера/Bluetooth/сон — позже; батарея и термозащита — обязательны до долгих сессий.
- x64-приложения в Windows 11 ARM64 идут через встроенную эмуляцию (Prism), ARM64-приложения — нативно.
- Это Windows 11 ARM64, не Windows 10 x64 и не Windows 7.

Запасной вариант для срочной работы, пока порт не готов: RDP/Parsec на Windows-ПК или Windows 365 из Kali.

## Что уже известно

Устройство: `OPD2403` / `caihong`, Snapdragon 8 Gen 3 (`SM8650P`), ARM64.
Сейчас: разблокированный загрузчик, кастомный GPT (`esp` 512 MiB FAT32, `linux` 180 GiB ext4),
UEFI Shelf в `boot_a`, Kali + OxygenOS. Anti-rollback присутствует, рабочего EDL-анбрика нет.

### Референсы (локально в `pad2-woa/refs/`)

| Репозиторий | Зачем |
| --- | --- |
| `rm9-windows-arm64` (0Re0-8192) | **Рабочий** Windows 11 ARM64 на SM8650 (RedMagic 9 Pro). Главный шаблон: MuChain (UEFI bring-up), ACPI-генераторы, Windows-драйверы, boot-flow, уроки безопасности. |
| `giulia-uefi-acpi` (Stvev25) | OnePlus Ace 5 (SM8650), WIP: WinPE грузится, установка Windows виснет на старте ядра. Есть `ref/Lenovo-TB321FU-DSDT.aml` — DSDT реального SM8650-устройства с Windows. |
| `onepluspad-2pro-woa` (zlj857857-alt) | OnePlus Pad 2 Pro (`erhai`, **SM8750/8 Elite**, не наш SoC). Пример полного install-flow: WinPE, UEFI RAM-boot через `fastboot boot`, драйвер-пак. |
| `pad2-os` (conasg) | Наш Shelf. Уже построен на Project Mu + SiliciumPkg, есть `caihongPkg`, UFS-драйвер, SimpleFb, GPT/boot-store, меню. |
| `Mu-Silicium` (Project-Silicium) | Базовый Mu UEFI. Есть `Platforms/OnePlus/giuliaPkg` (Ace 5, SM8650), `macanPkg`, `paganiPkg`, `Silicon/Qualcomm/LanaiPkg`. Драйверы Qualcomm — проприетарные бинарники из сабмодуля `Binaries` (`Project-Silicium/Device-Binaries`); платформы `caihong` там нет, как нет и в `Device-Binaries`. |
| `giulia-uefi-acpi` | Поверх Mu-Silicium: `AcpiTablesDxe` + `FdtDxe`/`LogToFileDxe`/`PsciDiagDxe`, DSDT (CPU/UFS/PCIe/SMMU), MADT/FADT/GTDT. Сборка в GitHub Actions: клон Mu-Silicium `--recursive`, патч `giulia-src-changes.patch`, `build_uefi.py -d giulia -r DEBUG`. |

### Ключевой вывод по pad2-os

Shelf — это уже Mu-Silicium с `caihongPkg`, но в DXE включён минимум:
CPU/GIC/таймеры, UFS, SimpleFb, FAT, консоль, переменные, сброс.
**Нет**: ACPI, PCIe/ECAM, SPMI/PMIC/RPMh, ADSP/pmic_glink (батарея/термика), USB host,
watchdog keepalive через ExitBootServices, UFS power-on write-protect для чужих LUN.
Это и есть объём работы по UEFI-части.

### Критические уроки из rm9 (safety)

- Windows-драйвер `storufs` перезаписал GPT-заголовки **на всех шести LUN** UFS → восстановление через EDL.
  Обязательно ставить UFS power-on write-protect на LUN'ы Android (в rm9: LUN1–LUN4) перед `ExitBootServices`.
- Зависшая Windows без термоконтроля раздула батарею. Нужны:
  keepalive watchdog Gunyah, доступ к батарее/температуре через ACPI + ADSP, аварийное отключение по температуре.
- Mутации GPT/разделов — только после полного бэкапа и при отключённых чужих LUN.

## Фазы

### Phase 0 — страховка и данные (на устройстве, ПК должен видеть планшет)
- [ ] Подключить планшет (Android + USB debugging; adb в `C:\platform-tools\adb.exe`).
- [ ] Зафиксировать: `ro.product.model`, версию OxygenOS, `fastboot getvar current-slot`, текущий GPT.
- [ ] Проверить наличие/целостность: `pad2-backup.tar` (partitions, GPT, inventory), OTA.zip,
      stock `boot_a.img`, текущие `rootfs.img`, `esp-native-dbg.img`, `pad2-uefi-shelf-avb.img`.
- [ ] Убедиться, что работает откат: `fastboot flash boot_a stock-boot_a.img` / Shelf.

### Phase 1 — базовая сборка UEFI (без изменений)
- [ ] Собрать UEFI из pad2-os (CI или WSL/Docker) — эталонный `pad2-uefi-shelf-avb.img`.
- [ ] RAM-boot через `fastboot boot` (USB 2.0 кабель/хаб), проверить меню/Kali/Android.

### Phase 2 — UEFI-платформа для WoA (caihongPkg)
- [ ] Экспериментальная сборка Mu с отладочным логом на ESP (`log.txt`).
- [ ] ACPI: MADT/FADT/GTDT/MCFG/IORT + DSDT (CPU, GIC ITS, SMMU, UFS, PCIe0/1, USB, PMIC/SPMI, RPMh).
      Ориентиры: Lenovo TB321FU DSDT, генераторы rm9, таблицы giulia.
- [ ] GOP-фреймбуфер для Windows boot (проверить SimpleFbDxe / режимы).
- [ ] UFS power-on write-protect для Android LUN перед ExitBootServices.
- [ ] Watchdog Gunyah keepalive (по rm9).
- [ ] ADSP/pmic_glink: батарея, температура, аварийное отключение.
- [ ] (по необходимости) PCIe0 + WCN7850, USB host DXC3 (клавиатура, установщик, внешний диск).

### Phase 3 — WinPE / установщик
- [ ] ARM64 WinPE с UFS-драйвером; загрузка с ESP/UFS-раздела; лог `ntbtlog.txt`/minidump.
- [ ] Отладить ранний хэнг ядра (как у giulia): MADT/FADT/IORT/SMMU, DSDT.

### Phase 4 — установка Windows 11 ARM64
- [ ] Выбрать схему: (A) NTFS+ESP на UFS (как rm9/Pad 2 Pro; нужна переразметка и бэкап)
      или (B) внешний USB-SSD (без переразметки, но нужен USB host в UEFI и поддержка загрузки с USB).
- [ ] Установка (tiny11core 25H2 ARM64 / Windows 11 ARM64), тестовый режим подписи драйверов.

### Phase 5 — драйверы и юзабилити
- [ ] Тач NT36532 (HID/SPI), кнопки, яркость KTZ8866.
- [ ] Батарея/термика, Wi-Fi WCN7850, звук.
- [ ] GPU Adreno 750 — отдельный большой проект (в rm9 GPU нет; у Pad 2 Pro свой KMD).
      Реалистичная цель первого этапа — рабочий стол на CPU-рендере через GOP.

## Открытые вопросы
- Где лежат артефакты сборки Kali (`pad2-backup.tar`, OTA, образы)? Локально не найдены.
- Как подключать планшет к ПК: Android adb / Kali ssh / fastboot.
- Схема установки Windows: UFS-раздел или внешний USB-SSD.
