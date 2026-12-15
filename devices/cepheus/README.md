# Xiaomi Mi 9 (`cepheus`)

В отдельных аппаратных прогонах подтверждены композиция CoreAnimation на Adreno 640, физический тач FTM5, кнопки, регулировка яркости Samsung EA8076 и сохранение `/private/var` в двух слотах UFS. Для звука проверен тракт ADSP и усилителя CS35L41, слышимый вывод пока не подтверждён. Wi-Fi и модем остаются без подтверждённой поддержки. Профиль записи UFS привязан к GPT и геометрии раздела `darwin` тестового телефона.

- [`board.dts`](board.dts) и [`soc.dtsi`](soc.dtsi) описывают плату и SM8150.
- [`a640/`](a640/) содержит профили сборки и код диагностики GPU, тача, звука и USB.
- [`uboot/`](uboot/) содержит исходные изменения U-Boot. [Патч UEFI](uefi-xnup-ram.patch) рассчитан на [Mu-Silicium `e51cd877e31c`](https://github.com/Project-Silicium/Mu-Silicium/commit/e51cd877e31c8fbb322032dc4cb6715e83d25ad3) и сопровождается [лицензией исходного проекта](uefi-LICENSE).

`build-ram.sh`, `boot-ufs.py` и средства из `a640/` используют подготовленные локальные комплекты. Готовые комплекты и журналы в репозиторий не входят. Для сценариев возврата в штатный Fastboot укажите `FASTBOOT_SERIAL` тестового телефона.

Для сборки ядра с профилем Adreno 640 на Linux настройте iPhoneOS SDK и LLVM по [инструкции XNU](../../Documentation/building.md). Укажите локальный каталог прошивки из `a640-stock.py`.

```sh
A640_KERNEL_ONLY=1 A640_FIRMWARE=/path/to/firmware \
  bash devices/cepheus/a640/build-kit.sh /path/to/new-build native-runtime
```
