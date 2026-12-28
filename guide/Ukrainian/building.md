# Збирання й тести на комп’ютері

[← Головна](README.md) · [English](../English/building.md) · **Українська** · [Русский](../Russian/building.md)

Виконуйте команди з кореня репозиторію в оболонці POSIX. Телефон не потрібен.

## 1. Перевірте вихідний код

Для повної перевірки використовуйте Linux із Bash 4 або новішою версією, Python 3.12, Git, Make та компілятором C. Додаткові інструменти й пакети SDK описано у [вимогах до збирання](../../Documentation/building.md).

```sh
make check
```

## 2. Перевірте меню завантаження Mi 9

Потрібен Clang із підтримкою AArch64 та бібліотеками AddressSanitizer і UndefinedBehaviorSanitizer. Ці команди встановлять залежності Python у локальному віртуальному середовищі.

```sh
python3 -m venv "$HOME/.venvs/cepheus"
. "$HOME/.venvs/cepheus/bin/activate"
python3 -m pip install -r devices/cepheus/picker/requirements.txt
python3 devices/cepheus/picker/test-mi9-uefi-fdt.py
python3 devices/cepheus/picker/test-mi9-uefi-keys.py
```

Перший тест перевіряє 55 синтетичних дерев пристроїв. Другий запускає код зчитування кнопок в Unicorn. В [інструкції до меню](../../devices/cepheus/picker/README.md) описано збирання образу з локальних файлів і 23 сценарії в емуляторі. Окремі перевірки наведено в [посібнику з драйверів](../../devices/cepheus/nabu/README.md).

## 3. Зберіть завантажувач

Переконайтеся, що доступні Clang та LLD із `lld-link`, і виконайте команду.

```sh
LOADER_CFLAGS=-DHAKIOS_PERSIST_LOGS=0 make loader
```

Результат — окремий компонент завантажувача. Для запуску системи також потрібні сумісні локальні системні файли, резидентний образ і прошивка з вашого телефона. Ознайомтеся з [обмеженнями встановлення](install.md).
