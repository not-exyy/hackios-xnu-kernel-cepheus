<img align="right" src="../../Documentation/assets/menu-1.png" width="220" alt="Меню OpenPick в эмуляторе со стандартной темой и выбранным пунктом iOS">

# iOS на Xiaomi Mi 9

HakiOS запускает iOS 27.2.1 на Xiaomi Mi 9 (`cepheus`, Snapdragon 855, `xnu-12377.121.6`). На телефоне через меню загрузки удалось запустить и Android 11, и iOS. На [иллюстрации](picker.md) показана стандартная тема из этого репозитория в эмуляторе.

## Язык

[English](../../README.md) · [Українська](../Ukrainian/README.md) · **Русский**

## ⚠️ Перед началом

> [!WARNING]
> **Только для Mi 9 (`cepheus`).** Это экспериментальный порт. В репозитории нет универсального установщика или пакета восстановления. Из-за образа с другого телефона ваше устройство может перестать загружаться.

## Что работает

- **Интерфейс** — домашний экран, экран блокировки, мультитач, регулировка яркости и композиция изображения на Adreno 640.
- **Мультимедиа** — в отдельных тестах проверены динамик, запись с микрофона и видео 720p с трёх камер.
- **Ограничения** — Wi-Fi, Bluetooth и сотовая связь недоступны. Зарядка, режим сна и сохранение данных требуют дальнейшей проверки.

## С чего начать

- [**📖 Прочитайте сначала**](important.md)
- [**📊 Поддержка оборудования**](status.md)
- [**🛠 Сборка и тесты на компьютере**](building.md)
- [**🎛 Меню загрузки**](picker.md)
- [**🔎 Проверка запущенной системы**](verify.md)
- [**📥 Установка**](install.md)
- [**🔄 Обновление**](update.md)
- [**🗑️ Удаление и восстановление**](uninstall.md)
- [**🔧 Решение проблем**](troubleshooting.md)

<br clear="right">

<details>
<summary><b>Для разработчиков</b></summary>

- [Поддержка платы Mi 9](../../devices/cepheus/)
- [Исходники и тесты драйверов](../../devices/cepheus/nabu/README.md)
- [Локальная сборка OpenPick](../../devices/cepheus/picker/README.md)
- [Требования для сборки XNU](../../Documentation/building.md)
- [Как принять участие](../../CONTRIBUTING.md)

</details>

## Благодарности и лицензии

В основе порта — [HakiOS](../../README.upstream.md) и [открытое ядро XNU](../../kernel/UPSTREAM) от Apple. Использованы [OpenPick](../../devices/cepheus/picker/README.md), [U-Boot](../../devices/cepheus/uboot/README.md) и наработки [Project Silicium](../../devices/cepheus/uefi-LICENSE). Каждый компонент сохраняет свою лицензию.

[APSL 2.0](../../LICENSES/other/APSL-2.0) · [MIT](../../LICENSES/preferred/MIT) · [GPL 2.0](../../devices/cepheus/uboot/gpl-2.0.txt) · [BSD 3-Clause](../../devices/cepheus/uboot/bsd-3-clause.txt) · [NOTICE](../../NOTICE.md)

<sub>Независимый проект, не связанный с Apple или Xiaomi. В репозиторий не входят закрытые файлы iOS, пакеты SDK, прошивки телефона и резервные копии разделов.</sub>
