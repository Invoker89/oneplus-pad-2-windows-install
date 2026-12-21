# Windows 11 ARM64 на OnePlus Pad 2 (OPD2403 / caihong)

> **Статус: WIP / research.** Репозиторий в активной разработке: UEFI-порт, ACPI и драйверы для запуска
> Windows 11 ARM64 с внешнего USB-C SSD на OnePlus Pad 2 (`OPD2403`, `caihong`, Snapdragon 8 Gen 3 / SM8650).
> Готовой инструкции по установке пока нет.

## Что это

Цель проекта — загрузка **Windows 11 ARM64** на OnePlus Pad 2 с внешнего USB-C SSD (внутренние разделы
Android и Kali Linux не изменяются). Windows 10 x64 и Windows 7 на ARM64 невозможны; Windows 10 ARM64 не цель.

## Платформа

- Устройство: OnePlus Pad 2 `OPD2403` (`caihong`), SM8650P, ARM64, разблокированный загрузчик.
- Внешний SSD: GPT, ESP FAT32 512 MiB + MSR 16 MiB + NTFS.
- Загрузка: UEFI (Mu-Silicium / Project Mu) + ACPI + драйверы; на этапе разработки — `fastboot boot` (RAM).

## Структура

- `uefi-overlay/` — пакет `caihongPkg` для Mu-Silicium, `caihong.toml`, DTB.
- `scripts/` — вспомогательные скрипты (бэкап текущего состояния, сборка UEFI).
- `.github/workflows/` — сборка UEFI в GitHub Actions.
- `PLAN.md` — текущий план, фазы, риски и результаты разведки.

## Безопасность

- Никогда не прошивайте разделы загрузочной цепочки (`xbl*`, `tz`, `abl`, `hyp`, `aop`, `uefi`, `devinfo`, `persist`, `modem*`).
- На устройстве присутствует anti-rollback; надёжного EDL-анбрика нет.
- Перед любыми изменениями делайте бэкап GPT и boot-разделов; эксперименты с UEFI — через `fastboot boot`.
- Windows-драйвер `storufs` может перезаписать GPT на всех LUN UFS: обязателен UFS power-on write-protect перед `ExitBootServices`.
- Без работающего термоконтроля не оставляйте Windows запущенной без присмотра (риск перегрева/вздутия батареи).

## Лицензия

GPL-2.0-only (см. `LICENSE`), кроме компонентов с иными лицензиями (Mu-Silicium — BSD-2-Clause и т.д.).
