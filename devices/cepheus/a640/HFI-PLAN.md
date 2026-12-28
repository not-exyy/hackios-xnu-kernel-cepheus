# Mi 9 GMU performance table

The SM8150 path uses the HFI layout in [adreno640_hfi_plan.h](../../../drivers/board/adreno640_hfi_plan.h). Use [the stock manifest](../a640-stock.json) to identify matching firmware. The [clock controller](../nabu/gpu/nabu-dcvs.h) selects the GPU row. The [bandwidth table](../nabu/gpu/nabu-bw-table.h) supplies the corresponding memory vote.

Keep the firmware, regulator tables and clock levels together. The test ceiling is 585 MHz. The thermal guard can lower the active row.
