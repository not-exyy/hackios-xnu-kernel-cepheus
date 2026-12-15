# HakiOS для Xiaomi Mi 9

Экспериментальный порт XNU (`xnu-12377.121.6`) на Xiaomi Mi 9 (`cepheus`, Snapdragon 855 / SM8150). На телефоне запускался SpringBoard из iOS 27.2.1 (`24B156`). Ядро и загрузчик стартуют из RAM, системный том в проверенной конфигурации читается с UFS.

| Каталог | Содержимое |
| --- | --- |
| [`kernel/`](kernel/) | Патчи и исходники HakiOS для сборки с открытым XNU |
| [`arch/arm64/boot/`](arch/arm64/boot/) | Загрузчик XNU и RX2, сборка UEFI-образа |
| [`devices/cepheus/`](devices/cepheus/) | Конфигурация Mi 9, патчи U-Boot и Mu-Silicium, сборка и статус порта |
| [`drivers/`](drivers/) и [`components/`](components/) | Драйверы платы, IOKit, Metal и аудио |
| [`darwin/`](darwin/), [`userland/`](userland/) | Инструменты сборки Darwin и открытая пользовательская среда |
| [`tools/`](tools/), [`workbench/`](workbench/), [`Documentation/`](Documentation/) | Сборочные инструменты, хостовые тесты и документация |

## Сборка

На хосте с Python 3.12+, `make`, Clang и `lld-link`:

```sh
make check
LOADER_CFLAGS=-DHAKIOS_PERSIST_LOGS=0 make loader
```

Сборка подхватывает `devices/cepheus/board.dts`. [Сборка XNU и требования к SDK](Documentation/building.md) описаны в документации HakiOS. Для запуска iOS нужны локальные файлы IPSW, образы разделов и прошивки самого Mi 9.

## Основа и лицензии

Дерево ядра основано на [HakiOS common `e72c3edd61e1`](https://github.com/oosexgang/hakios-xnu-kernel/commit/e72c3edd61e1fde30a1588fabdfb6c00b97b861e). Лицензии и происхождение компонентов описаны в [NOTICE.md](NOTICE.md) и заголовках файлов.
