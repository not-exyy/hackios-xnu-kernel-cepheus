# U-Boot и RX2 на Mi 9

`donor.patch` и `readonly.patch` накладываются на [U-Boot `ece349ade297`](https://github.com/u-boot/u-boot/commit/ece349ade2973e220f524ce59e59711cc919263f). `donor.config` фиксирует конфигурацию платы. Условия исходных файлов указаны в заголовках, тексты лицензий [GPL 2.0](gpl-2.0.txt) и [BSD 3-Clause](bsd-3-clause.txt) приложены.

Ubuntu 24.04 использует GNU Make и `aarch64-linux-gnu-gcc` 13.3. На macOS используются `gmake` и исходный `aarch64-elf-gcc`. Из корня репозитория запустите:

```sh
python3 devices/cepheus/a640/build-ufs-var-provider.py build/cepheus-uboot-ro
```

`--uboot-source` принимает локальный Git-чекаут U-Boot. По умолчанию собирается вариант с чтением UFS. `--archive` выбирает вариант записи в два проверяемых слота `var_store`. Контрольные суммы обеих сборок на Ubuntu зафиксированы в [ubuntu-24.04.json](ubuntu-24.04.json). `quiet.patch` содержит настройку `hakios_status=0` для отдельного профиля загрузки.

Расширения RX2 для A640 генерирует [prepare-rsc-trace.py](../a640/prepare-rsc-trace.py) в копии `arch/arm64/boot` в режиме `rx2-native`. [build-uboot-rx2.py](../a640/build-uboot-rx2.py) компонует образ из локального U-Boot и RX2.
