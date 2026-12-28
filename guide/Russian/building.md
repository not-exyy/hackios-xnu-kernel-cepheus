# Сборка и тесты на компьютере

[← Главная](README.md) · [English](../English/building.md) · [Українська](../Ukrainian/building.md) · **Русский**

Выполняйте команды из корня репозитория в оболочке POSIX. Телефон не нужен.

## 1. Проверьте исходный код

Для полной проверки используйте Linux с Bash 4 или новее, Python 3.12, Git, Make и компилятором C. Дополнительные инструменты и пакеты SDK описаны в [требованиях для сборки](../../Documentation/building.md).

```sh
make check
```

## 2. Проверьте меню загрузки Mi 9

Нужен Clang с поддержкой AArch64 и библиотеками AddressSanitizer и UndefinedBehaviorSanitizer. Эти команды установят зависимости Python в локальном виртуальном окружении.

```sh
python3 -m venv "$HOME/.venvs/cepheus"
. "$HOME/.venvs/cepheus/bin/activate"
python3 -m pip install -r devices/cepheus/picker/requirements.txt
python3 devices/cepheus/picker/test-mi9-uefi-fdt.py
python3 devices/cepheus/picker/test-mi9-uefi-keys.py
```

Первый тест проверяет 55 синтетических деревьев устройств. Второй запускает код чтения кнопок в Unicorn. [Инструкция по сборке меню](../../devices/cepheus/picker/README.md) описывает подготовку образа из локальных файлов и 23 сценария в эмуляторе. Отдельные проверки приведены в [руководстве по драйверам](../../devices/cepheus/nabu/README.md).

## 3. Соберите загрузчик

Убедитесь, что доступны Clang и LLD с `lld-link`, и выполните команду.

```sh
LOADER_CFLAGS=-DHAKIOS_PERSIST_LOGS=0 make loader
```

Результат — отдельный компонент загрузчика. Для запуска системы также нужны совместимые локальные системные файлы, резидентный образ и прошивка с вашего телефона. Ознакомьтесь с [ограничениями установки](install.md).
