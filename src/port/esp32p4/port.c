#define DMOD_ENABLE_REGISTRATION    ON
#include "dmod.h"
#include "dmqspi_port.h"
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include "esp32p4_regs.h"
#include "hal/psram_ctrlr_ll.h"
#include "hal/mspi_ll.h"
#include "hal/mmu_ll.h"
#include "hal/ldo_ll.h"
#include "soc/pmu_reg.h"
#include "soc/lp_clkrst_reg.h"
#include "soc/lp_i2c_ana_mst_reg.h"
#include "soc/lpperi_struct.h"
#include "soc/regi2c_mpll.h"
#include "rom/cache.h"

/*
 * The PSRAM controller of the ESP32-P4 (rev 3.x) as a dmqspi port, for the RAM inside the package (instance 1).
 *
 *  - The controller is MSPI2 (memory mapped, through the L2 cache and the PSRAM MMU) and MSPI3 (the commands). The flash of the
 *    firmware is on MSPI0/1, so nothing here disturbs the code that runs.
 *  - Its supply (LDO_VO2, 1.8 V) and its clock (the MPLL, 400 MHz) are set up here.
 *  - Commands go out by MSPI3 on eight lines in the DTR mode (the mode registers of the chip are reached that way also when the
 *    data are sixteen lines wide). The mapped window uses sixteen lines with data_lines=16.
 *  - The sampling of the data is not tuned: up to 20 MHz.
 */

#define MPLL_MHZ            400U
#define MAX_CLOCK_HZ        20000000U       /* above it the DQS timing has to be tuned */
#define LDO_PSRAM_UNIT      1               /* LDO_VO2 */
#define LDO_PSRAM_MV        1800
#define PSRAM_VADDR         0x48000000U
#define MMU_ID_PSRAM        1U
#define PAGE_SIZE           0x10000U
#define MAX_PAGES           1024U
#define CALIBRATION_LOOPS   1000000U

/* The routines of the ROM (esp32p4.rom.ld, revision 3): addresses, not symbols, so nothing has to be relocated */
#define ROM_SPI_CMD_CONFIG      0x4fc00108U
#define ROM_SPI_CMD_START       0x4fc0010cU
#define ROM_SPI_SET_OP_MODE     0x4fc00110U
#define ROM_CACHE_INVALIDATE    0x4fc003e4U
#define ROM_CACHE_WRITEBACK     0x4fc003f4U
#define ROM_DELAY_US            0x4fc0003cU
#define ROM_SOFTWARE_RESET      0x4fc00094U

static struct
{
    bool                ready;
    dmqspi_config_t     config;
    dmqspi_mode_t       mode;
    uint32_t            clock_hz;
    uint32_t            pages;
} s_q;

/* ---- What the ll headers of ESP-IDF call ---- */

void esp_rom_spi_set_op_mode(int spi_num, esp_rom_spiflash_read_mode_t mode)
{
    ((void (*)(int, esp_rom_spiflash_read_mode_t))ROM_SPI_SET_OP_MODE)(spi_num, mode);
}

void esp_rom_spi_cmd_config(int spi_num, esp_rom_spi_cmd_t *cmd)
{
    ((void (*)(int, esp_rom_spi_cmd_t *))ROM_SPI_CMD_CONFIG)(spi_num, cmd);
}

void esp_rom_spi_cmd_start(int spi_num, uint8_t *rx_buf, uint16_t rx_len, uint8_t cs_en_mask, bool is_write_erase)
{
    ((void (*)(int, uint8_t *, uint16_t, uint8_t, bool))ROM_SPI_CMD_START)(spi_num, rx_buf, rx_len, cs_en_mask, is_write_erase);
}

void esp_rom_software_reset_system(void)
{
    ((void (*)(void))ROM_SOFTWARE_RESET)();
}

uint32_t efuse_hal_chip_revision(void)
{
    uint32_t major = (EFUSE.rd_mac_sys_2.wafer_version_major_hi << 2) | EFUSE.rd_mac_sys_2.wafer_version_major_lo;
    return major * 100U + EFUSE.rd_mac_sys_2.wafer_version_minor;
}

uint32_t efuse_hal_blk_version(void)
{
    return EFUSE.rd_mac_sys_2.blk_version_major * 100U + EFUSE.rd_mac_sys_2.blk_version_minor;
}

static void delay_us(uint32_t us)
{
    ((void (*)(uint32_t))ROM_DELAY_US)(us);
}

/* ---- Supply and clock ---- */

static void ldo_start(void)
{
    uint8_t dref = 0, mul = 0;
    bool use_rail = false;

    ldo_ll_enable_current_limit(LDO_PSRAM_UNIT, true);
    ldo_ll_voltage_to_dref_mul(LDO_PSRAM_UNIT, LDO_PSRAM_MV, &dref, &mul, &use_rail);
    ldo_ll_adjust_voltage(LDO_PSRAM_UNIT, dref, mul, use_rail);
    ldo_ll_set_owner(LDO_PSRAM_UNIT, LDO_LL_UNIT_OWNER_SW);
    ldo_ll_enable_ripple_suppression(LDO_PSRAM_UNIT, true);
    ldo_ll_enable(LDO_PSRAM_UNIT, true);
    ldo_ll_enable_current_limit(LDO_PSRAM_UNIT, false);
}

/* A register of an analog block behind the internal I2C master of the LP domain */
static void regi2c_wait(void)
{
    for (uint32_t i = 0; i < CALIBRATION_LOOPS && (REG_READ(LP_I2C_ANA_MST_I2C0_CTRL_REG) & BIT(25)) != 0U; i++)
    {
    }
}

static uint32_t mpll_i2c_address(uint8_t address)
{
    /* the MPLL is selected by bit 9 of ANA_CONF2 */
    REG_SET_FIELD(LP_I2C_ANA_MST_ANA_CONF2_REG, LP_I2C_ANA_MST_ANA_CONF2, 0);
    REG_SET_FIELD(LP_I2C_ANA_MST_ANA_CONF1_REG, LP_I2C_ANA_MST_ANA_CONF1, 0);
    REG_SET_BIT(LP_I2C_ANA_MST_ANA_CONF2_REG, BIT(9));
    return (uint32_t)I2C_MPLL | ((uint32_t)address << 8);
}

static uint8_t mpll_read(uint8_t address)
{
    uint32_t command = mpll_i2c_address(address);
    regi2c_wait();
    REG_WRITE(LP_I2C_ANA_MST_I2C0_CTRL_REG, command);
    regi2c_wait();
    return (uint8_t)(REG_READ(LP_I2C_ANA_MST_I2C0_CTRL_REG) >> 16);
}

static void mpll_write(uint8_t address, uint8_t value)
{
    uint32_t command = mpll_i2c_address(address) | BIT(24) | ((uint32_t)value << 16);
    regi2c_wait();
    REG_WRITE(LP_I2C_ANA_MST_I2C0_CTRL_REG, command);
    regi2c_wait();
}

static int mpll_start(void)
{
    REG_SET_BIT(PMU_RF_PWC_REG, PMU_MSPI_PHY_XPD);
    REG_SET_BIT(LP_CLKRST_HP_CLK_CTRL_REG, LP_CLKRST_HP_MPLL_500M_CLK_EN);
    delay_us(10);
    LPPERI.clk_en.ck_en_lp_i2cmst = 1;

    HP_SYS_CLKRST.ana_pll_ctrl0.reg_mspi_cal_stop = 0;      /* calibration runs */
    mpll_write(I2C_MPLL_DHREF, mpll_read(I2C_MPLL_DHREF) | (3U << I2C_MPLL_DHREF_LSB));
    uint8_t rstb = mpll_read(I2C_MPLL_IR_CAL_RSTB);
    mpll_write(I2C_MPLL_IR_CAL_RSTB, rstb & 0xDFU);
    mpll_write(I2C_MPLL_IR_CAL_RSTB, rstb | (1U << I2C_MPLL_IR_CAL_RSTB_lSB));
    /* f = 40 MHz * (div + 1) / (ref_div + 1) */
    mpll_write(I2C_MPLL_DIV_REG_ADDR, (uint8_t)(((MPLL_MHZ / 20U - 1U) << 3) | 1U));

    uint32_t loops = 0;
    while (!HP_SYS_CLKRST.ana_pll_ctrl0.reg_mspi_cal_end && loops < CALIBRATION_LOOPS)
        loops++;
    HP_SYS_CLKRST.ana_pll_ctrl0.reg_mspi_cal_stop = 1;
    return loops < CALIBRATION_LOOPS ? 0 : -ETIMEDOUT;
}

/* ---- The controller ---- */

static void controller_start(uint32_t clock_mhz)
{
    int __DECLARE_RCC_ATOMIC_ENV __attribute__((unused)) = 0;

    psram_ctrlr_ll_enable_module_clock(PSRAM_CTRLR_LL_MSPI_ID_2, true);
    psram_ctrlr_ll_reset_module_clock(PSRAM_CTRLR_LL_MSPI_ID_2);
    psram_ctrlr_ll_select_clk_source(PSRAM_CTRLR_LL_MSPI_ID_2, PSRAM_CLK_SRC_MPLL);
    psram_ctrlr_ll_select_clk_source(PSRAM_CTRLR_LL_MSPI_ID_3, PSRAM_CLK_SRC_MPLL);

    mspi_timing_ll_pin_drv_set(2);
    mspi_timing_ll_enable_dqs(true);

    psram_ctrlr_ll_set_cs_setup(PSRAM_CTRLR_LL_MSPI_ID_2, 4);
    psram_ctrlr_ll_set_cs_hold(PSRAM_CTRLR_LL_MSPI_ID_2, 4);
    psram_ctrlr_ll_set_cs_hold_delay(PSRAM_CTRLR_LL_MSPI_ID_2, 3);
    psram_ctrlr_ll_enable_split_trans(PSRAM_CTRLR_LL_MSPI_ID_2, true);
    psram_ctrlr_ll_set_page_size(PSRAM_CTRLR_LL_MSPI_ID_2, 2048);
    psram_ctrlr_ll_enable_16to18_ecc(PSRAM_CTRLR_LL_MSPI_ID_2, false);
    psram_ctrlr_ll_enable_ecc_addr_conversion(PSRAM_CTRLR_LL_MSPI_ID_2, false);
    psram_ctrlr_ll_enable_pms_region_ecc(PSRAM_CTRLR_LL_MSPI_ID_2, 0, false);
    psram_ctrlr_ll_set_bus_clock(PSRAM_CTRLR_LL_MSPI_ID_2, MPLL_MHZ / clock_mhz);
    psram_ctrlr_ll_set_bus_clock(PSRAM_CTRLR_LL_MSPI_ID_3, MPLL_MHZ / clock_mhz);
    psram_ctrlr_ll_enable_dll(PSRAM_CTRLR_LL_MSPI_ID_2, true);
    psram_ctrlr_ll_enable_dll(PSRAM_CTRLR_LL_MSPI_ID_3, true);
}

/* What the cache sends for a read and for a write of the mapped window. The dummy of the request is in cycles of the bus, the
 * controller counts both edges. */
static void controller_map(const dmqspi_map_request_t *request)
{
    const dmqspi_command2_t *rd = &request->read_cmd;
    const dmqspi_command2_t *wr = &request->write_cmd;
    uint32_t id = PSRAM_CTRLR_LL_MSPI_ID_2;

    psram_ctrlr_ll_set_wr_cmd(id, 16, wr->instruction);
    psram_ctrlr_ll_set_rd_cmd(id, 16, rd->instruction);
    psram_ctrlr_ll_set_addr_bitlen(id, 32);
    psram_ctrlr_ll_enable_4byte_addr(id, true);
    psram_ctrlr_ll_set_wr_dummy(id, 2U * wr->cmd.dummy_cycles);
    psram_ctrlr_ll_set_rd_dummy(id, 2U * rd->cmd.dummy_cycles);
    psram_ctrlr_ll_enable_variable_dummy(id, true);
    psram_ctrlr_ll_enable_wr_dummy_level_control(id, true);
    psram_ctrlr_ll_enable_ddr_wr_data_swap(id, false);
    psram_ctrlr_ll_enable_ddr_rd_data_swap(id, false);
    psram_ctrlr_ll_enable_ddr_mode(id, true);
    psram_ctrlr_ll_enable_oct_line_mode(id, true);
    psram_ctrlr_ll_enable_hex_data_line_mode(id, s_q.config.data_lines == 16U);
    psram_ctrlr_ll_enable_axi_access(id, true);
    psram_ctrlr_ll_enable_wr_splice(id, true);
    psram_ctrlr_ll_enable_rd_splice(id, true);
    psram_ctrlr_ll_enable_variable_dummy(PSRAM_CTRLR_LL_MSPI_ID_3, true);
}

/** A command on MSPI3: the instruction of 16 bits and the address of 32 on eight lines, DTR */
static int execute(const dmqspi_command2_t *c2, const void *tx, void *rx)
{
    const dmqspi_command_t *c = &c2->cmd;
    uint32_t bytes = c->data_lines != dmqspi_lines_none ? c->data_size : 0U;

    if (!s_q.ready)
        return -ENODEV;
    if (c2->instruction_size != dmqspi_instr_16bit || c->instruction_lines != dmqspi_lines_8 || !c->ddr || bytes > PSRAM_CTRLR_LL_FIFO_MAX_BYTES)
        return -ENOTSUP;

    uint32_t data[PSRAM_CTRLR_LL_FIFO_MAX_BYTES / sizeof(uint32_t)] = { 0 };
    if (tx != NULL)
        memcpy(data, tx, bytes);

    Dmod_EnterCritical();
    psram_ctrlr_ll_common_transaction(PSRAM_CTRLR_LL_MSPI_ID_3, c2->instruction, 16, c->address,
                                      c->address_lines != dmqspi_lines_none ? 32 : 0, 2U * c->dummy_cycles,
                                      tx != NULL ? (uint8_t *)data : NULL, tx != NULL ? bytes * 8U : 0U,
                                      rx != NULL ? (uint8_t *)data : NULL, rx != NULL ? bytes * 8U : 0U, false);
    Dmod_ExitCritical();

    if (rx != NULL)
        memcpy(rx, data, bytes);
    return 0;
}

static void cache_call(uint32_t rom, uint32_t map, uint32_t address, uint32_t size)
{
    ((int (*)(uint32_t, uint32_t, uint32_t))rom)(map, address, size);
}

/** The range of the window, or false when it is not (all) in it */
static bool window_range(uint32_t offset, uint32_t size, uint32_t *address)
{
    uint32_t window = s_q.pages * PAGE_SIZE;
    if (!s_q.ready || s_q.mode != dmqspi_mode_memory_mapped || size == 0U || offset >= window || size > window - offset)
        return false;
    *address = PSRAM_VADDR + offset;
    return true;
}

/* ---- DMOD lifecycle ---- */

int dmod_init(const Dmod_Config_t *Config)
{
    DMOD_LOG_INFO("DMQSPI port module initialized (ESP32-P4 PSRAM)\n");
    return 0;
}

int dmod_deinit(void)
{
    return 0;
}

/* ---- Port API ---- */

dmod_dmqspi_port_api_declaration(1.0, int, _init, ( const dmqspi_config_t *config ))
{
    if (config == NULL || config->instance != 1U)
        return -EINVAL;
    if (s_q.ready)
        return -EBUSY;
    if (config->data_lines != 8U && config->data_lines != 16U)
        return -ENOTSUP;
    uint32_t clock_mhz = config->clock_hz / 1000000U;
    if (config->clock_hz > MAX_CLOCK_HZ || clock_mhz == 0U)
    {
        DMOD_LOG_ERROR("dmqspi: %u Hz: this port runs the PSRAM at 1..%u MHz\n", (unsigned)config->clock_hz, (unsigned)(MAX_CLOCK_HZ / 1000000U));
        return -ENOTSUP;
    }

    Dmod_EnterCritical();
    ldo_start();
    Dmod_ExitCritical();
    delay_us(1000);                 /* the supply and the chip settle */

    Dmod_EnterCritical();
    int ret = mpll_start();
    if (ret == 0)
        controller_start(clock_mhz);
    Dmod_ExitCritical();
    if (ret != 0)
    {
        DMOD_LOG_ERROR("dmqspi: the MPLL did not calibrate\n");
        return ret;
    }

    s_q.config = *config;
    s_q.clock_hz = MPLL_MHZ / (MPLL_MHZ / clock_mhz) * 1000000U;
    s_q.mode = dmqspi_mode_indirect;
    s_q.ready = true;
    return 0;
}

dmod_dmqspi_port_api_declaration(1.0, int, _deinit, ( dmqspi_instance_t instance ))
{
    if (instance != 1U)
        return 0;
    s_q.ready = false;
    return 0;
}

dmod_dmqspi_port_api_declaration(1.0, int, _command, ( dmqspi_instance_t instance, const dmqspi_command2_t *cmd ))
{
    if (instance != 1U || cmd == NULL || cmd->cmd.data_lines != dmqspi_lines_none)
        return -EINVAL;
    return execute(cmd, NULL, NULL);
}

dmod_dmqspi_port_api_declaration(1.0, int, _read, ( dmqspi_instance_t instance, const dmqspi_command2_t *cmd, void *data ))
{
    if (instance != 1U || cmd == NULL || data == NULL || cmd->cmd.data_lines == dmqspi_lines_none || cmd->cmd.data_size == 0U)
        return -EINVAL;
    return execute(cmd, NULL, data);
}

dmod_dmqspi_port_api_declaration(1.0, int, _write, ( dmqspi_instance_t instance, const dmqspi_command2_t *cmd, const void *data ))
{
    if (instance != 1U || cmd == NULL || data == NULL || cmd->cmd.data_lines == dmqspi_lines_none || cmd->cmd.data_size == 0U)
        return -EINVAL;
    return execute(cmd, data, NULL);
}

dmod_dmqspi_port_api_declaration(1.0, int, _auto_poll, ( dmqspi_instance_t instance, const dmqspi_command2_t *cmd, const dmqspi_poll_t *poll ))
{
    return -ENOTSUP;        /* a RAM has no busy status to wait for */
}

dmod_dmqspi_port_api_declaration(1.0, int, _enter_memory_mapped, ( dmqspi_instance_t instance, const dmqspi_map_request_t *request, dmqspi_map_info_t *info ))
{
    if (instance != 1U || request == NULL || !s_q.ready)
        return -EINVAL;
    if (s_q.mode == dmqspi_mode_memory_mapped)
        return -EBUSY;
    if (!request->writable)
        return -ENOTSUP;
    uint32_t pages = s_q.config.flash_size_bytes / PAGE_SIZE;
    if (pages == 0U || pages > MAX_PAGES)
        return -EINVAL;

    Dmod_EnterCritical();
    controller_map(request);
    for (uint32_t i = 0; i < pages; i++)
        mmu_ll_write_entry(MMU_ID_PSRAM, i, mmu_ll_format_paddr(MMU_ID_PSRAM, i * PAGE_SIZE, MMU_TARGET_PSRAM0), MMU_TARGET_PSRAM0);
    cache_call(ROM_CACHE_INVALIDATE, CACHE_MAP_L1_DCACHE | CACHE_MAP_L2_CACHE, PSRAM_VADDR, pages * PAGE_SIZE);
    Dmod_ExitCritical();

    s_q.pages = pages;
    s_q.mode = dmqspi_mode_memory_mapped;
    if (info != NULL)
    {
        info->base = PSRAM_VADDR;
        info->size = pages * PAGE_SIZE;
        info->clock_hz = s_q.clock_hz;
    }
    return 0;
}

dmod_dmqspi_port_api_declaration(1.0, int, _exit_memory_mapped, ( dmqspi_instance_t instance ))
{
    if (instance != 1U || !s_q.ready)
        return -EINVAL;
    s_q.mode = dmqspi_mode_indirect;
    return 0;
}

dmod_dmqspi_port_api_declaration(1.0, uintptr_t, _get_mapped_base, ( dmqspi_instance_t instance ))
{
    return instance == 1U && s_q.ready && s_q.mode == dmqspi_mode_memory_mapped ? PSRAM_VADDR : 0;
}

dmod_dmqspi_port_api_declaration(1.0, dmqspi_mode_t, _get_mode, ( dmqspi_instance_t instance ))
{
    return s_q.mode;
}

dmod_dmqspi_port_api_declaration(1.0, void, _flush_mapped, ( dmqspi_instance_t instance, uint32_t offset, uint32_t size ))
{
    uint32_t address = 0;
    if (instance == 1U && window_range(offset, size, &address))
    {
        cache_call(ROM_CACHE_WRITEBACK, CACHE_MAP_L1_DCACHE, address, size);
        cache_call(ROM_CACHE_WRITEBACK, CACHE_MAP_L2_CACHE, address, size);
    }
}

dmod_dmqspi_port_api_declaration(1.0, void, _invalidate_mapped, ( dmqspi_instance_t instance, uint32_t offset, uint32_t size ))
{
    uint32_t address = 0;
    if (instance == 1U && window_range(offset, size, &address))
        cache_call(ROM_CACHE_INVALIDATE, CACHE_MAP_L1_DCACHE | CACHE_MAP_L2_CACHE, address, size);
}
