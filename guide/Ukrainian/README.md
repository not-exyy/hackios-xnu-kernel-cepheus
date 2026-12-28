<img align="right" src="../../Documentation/assets/menu-1.png" width="220" alt="Меню OpenPick в емуляторі зі стандартною темою та вибраним пунктом iOS">

# iOS на Xiaomi Mi 9

HakiOS запускає iOS 27.2.1 на Xiaomi Mi 9 (`cepheus`, Snapdragon 855, `xnu-12377.121.6`). На телефоні через меню завантаження вдалося запустити і Android 11, і iOS. На [ілюстрації](picker.md) показано стандартну тему з цього репозиторію в емуляторі.

## Мова

[English](../../README.md) · **Українська** · [Русский](../Russian/README.md)

## ⚠️ Перед початком

> [!WARNING]
> **Лише для Mi 9 (`cepheus`).** Це експериментальний порт. У репозиторії немає універсального інсталятора чи пакета відновлення. Через образ з іншого телефона ваш пристрій може перестати завантажуватися.

## Що працює

- **Інтерфейс** — початковий екран, екран блокування, мультитач, регулювання яскравості й композиція зображення на Adreno 640.
- **Мультимедіа** — в окремих тестах перевірено динамік, запис із мікрофона та відео 720p з трьох камер.
- **Обмеження** — Wi-Fi, Bluetooth і мобільний зв’язок недоступні. Заряджання, режим сну й збереження даних потребують подальшої перевірки.

## З чого почати

- [**📖 Прочитайте спершу**](important.md)
- [**📊 Стан підтримки обладнання**](status.md)
- [**🛠 Збирання й тести на комп’ютері**](building.md)
- [**🎛 Меню завантаження**](picker.md)
- [**🔎 Перевірка запущеної системи**](verify.md)
- [**📥 Встановлення**](install.md)
- [**🔄 Оновлення**](update.md)
- [**🗑️ Видалення й відновлення**](uninstall.md)
- [**🔧 Усунення несправностей**](troubleshooting.md)

<br clear="right">

<details>
<summary><b>Для розробників</b></summary>

- [Підтримка плати Mi 9](../../devices/cepheus/)
- [Код і тести драйверів](../../devices/cepheus/nabu/README.md)
- [Локальне збирання OpenPick](../../devices/cepheus/picker/README.md)
- [Вимоги для збирання XNU](../../Documentation/building.md)
- [Як долучитися](../../CONTRIBUTING.md)

</details>

## Подяки й ліцензії

В основі порту — [HakiOS](../../README.upstream.md) та [відкрите ядро XNU](../../kernel/UPSTREAM) від Apple. Використано [OpenPick](../../devices/cepheus/picker/README.md), [U-Boot](../../devices/cepheus/uboot/README.md) і напрацювання [Project Silicium](../../devices/cepheus/uefi-LICENSE). Кожен компонент зберігає власну ліцензію.

[APSL 2.0](../../LICENSES/other/APSL-2.0) · [MIT](../../LICENSES/preferred/MIT) · [GPL 2.0](../../devices/cepheus/uboot/gpl-2.0.txt) · [BSD 3-Clause](../../devices/cepheus/uboot/bsd-3-clause.txt) · [NOTICE](../../NOTICE.md)

<sub>Незалежний проєкт без зв’язку з Apple чи Xiaomi. До репозиторію не входять закриті файли iOS, пакети SDK, прошивки телефона та резервні копії розділів.</sub>
