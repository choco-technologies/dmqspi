#ifndef ESP32P4_REGS_H
#define ESP32P4_REGS_H

/* The peripherals that the headers of ESP-IDF take from its linker script (soc/esp32p4/ld/esp32p4.peripherals.ld): a module
 * cannot hold absolute symbols, so they are fixed addresses here. Include before any ll header. */
#include "soc/efuse_struct.h"
#include "soc/hp_sys_clkrst_struct.h"
#include "soc/iomux_mspi_pin_struct.h"
#include "soc/lpperi_struct.h"
#include "soc/pmu_struct.h"
#include "soc/spi1_mem_s_struct.h"
#include "soc/spi_mem_s_struct.h"

#define EFUSE           (*(efuse_dev_t *)0x5012D000U)
#define HP_SYS_CLKRST   (*(hp_sys_clkrst_dev_t *)0x500E6000U)
#define LPPERI          (*(lpperi_dev_t *)0x50120000U)
#define MSPI_IOMUX      (*(iomux_mspi_pin_dev_t *)0x500E1200U)
#define PMU             (*(pmu_dev_t *)0x50115000U)
#define SPIMEM2         (*(spi_mem_s_dev_t *)0x5008E000U)
#define SPIMEM3         (*(spi1_mem_s_dev_t *)0x5008F000U)

#endif /* ESP32P4_REGS_H */
