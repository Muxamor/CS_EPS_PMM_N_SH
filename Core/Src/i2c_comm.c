#include "stm32l4xx.h"
#include "stm32l4xx_ll_i2c.h"
#include <stddef.h>
#include "i2c_comm.h"

/* Blocking master transfers. Addresses are unshifted 7-bit device addresses;
 * register addresses and multi-byte values are sent most significant byte first.
 * I2C_TIMEOUT is a polling iteration limit, not a duration in milliseconds.
 * Calls using the same peripheral must be serialized by the caller.
 */
#define I2C_TRANSFER_ERRORS (I2C_ISR_NACKF | I2C_ISR_BERR | I2C_ISR_ARLO | I2C_ISR_OVR | I2C_ISR_TIMEOUT)
#define I2C_MAX_NBYTES 255U

/** Wait until the flag differs from flag_state, with error/timeout checks. */
ErrorStatus I2C_check_flag(uint32_t (*check_flag)( I2C_TypeDef *), I2C_TypeDef *I2Cx, uint8_t flag_state)
{
    if ((I2Cx == NULL) || (check_flag == NULL) || (flag_state > SET)) {
        return ERROR;
    }

    for (uint32_t counter = 0; counter < I2C_TIMEOUT; counter++) {
        uint32_t status = I2Cx->ISR;

        /* NACK and STOP may be set together: errors take precedence. */
        if ((status & I2C_TRANSFER_ERRORS) != 0U) {
            return ERROR;
        }

        if (check_flag(I2Cx) != flag_state) {
            return ((I2Cx->ISR & I2C_TRANSFER_ERRORS) == 0U) ? SUCCESS : ERROR;
        }

        /* A premature STOP cannot satisfy a pending data/TC/TCR request.
         * RXNE is checked first because the last byte and STOP can coexist.
         */
        if (((status & I2C_ISR_STOPF) != 0U) && (flag_state == RESET) &&
            ((check_flag == LL_I2C_IsActiveFlag_TXIS) ||
             (check_flag == LL_I2C_IsActiveFlag_RXNE) ||
             (check_flag == LL_I2C_IsActiveFlag_TC) ||
             (check_flag == LL_I2C_IsActiveFlag_TCR))) {
            return ERROR;
        }
    }

    return ERROR;
}

/** Clear stale status only when idle; never reset a busy peripheral. */
void I2C_Clear_Error_Flags(I2C_TypeDef *I2Cx)
{
    if ((I2Cx == NULL) || LL_I2C_IsActiveFlag_BUSY(I2Cx)) {
        return;
    }

    LL_I2C_ClearFlag_NACK(I2Cx);
    LL_I2C_ClearFlag_BERR(I2Cx);
    LL_I2C_ClearFlag_ARLO(I2Cx);
    LL_I2C_ClearFlag_OVR(I2Cx);
    LL_I2C_ClearSMBusFlag_TIMEOUT(I2Cx);
    LL_I2C_ClearFlag_STOP(I2Cx);
    LL_I2C_ClearFlag_TXE(I2Cx); /* Flush a byte left in TXDR by a failed write. */
    if (LL_I2C_IsActiveFlag_RXNE(I2Cx)) {
        (void)LL_I2C_ReceiveData8(I2Cx);
    }
}

static ErrorStatus I2C_Prepare(I2C_TypeDef *I2Cx, uint8_t slave_addr)
{
    if ((I2Cx == NULL) || (slave_addr > 0x7FU) || !LL_I2C_IsEnabled(I2Cx)) {
        return ERROR;
    }

    /* Old error flags are allowed here. Another master may own the bus;
     * do not send STOP or toggle PE to force BUSY to clear.
     */
    for (uint32_t counter = 0; counter < I2C_TIMEOUT; counter++) {
        if (!LL_I2C_IsActiveFlag_BUSY(I2Cx)) {
            I2C_Clear_Error_Flags(I2Cx);
            return SUCCESS;
        }
    }

    return ERROR;
}

/** Best-effort bounded termination of a transfer started by this driver. */
static ErrorStatus I2C_Abort(I2C_TypeDef *I2Cx)
{
    uint32_t status = I2Cx->ISR;

    /* ARLO means this peripheral no longer owns the bus. */
    if (((status & (I2C_ISR_ARLO | I2C_ISR_STOPF)) == 0U) &&
        ((status & I2C_ISR_BUSY) != 0U)) {
        LL_I2C_GenerateStopCondition(I2Cx);
    }

    for (uint32_t counter = 0; counter < I2C_TIMEOUT; counter++) {
        status = I2Cx->ISR;
        if ((status & I2C_ISR_ARLO) != 0U) {
            break;
        }
        if ((status & I2C_ISR_BUSY) == 0U) {
            break;
        }
    }

    /* If the bus is stuck, leave it alone and return ERROR. Physical bus
     * recovery is separate from this driver; the next call also waits idle.
     */
    I2C_Clear_Error_Flags(I2Cx);
    return ERROR;
}

static ErrorStatus I2C_Send_Byte(I2C_TypeDef *I2Cx, uint8_t value)
{
    if (I2C_check_flag(LL_I2C_IsActiveFlag_TXIS, I2Cx, RESET) != SUCCESS) {
        return ERROR;
    }
    LL_I2C_TransmitData8(I2Cx, value);
    return SUCCESS;
}

static ErrorStatus I2C_Finish(I2C_TypeDef *I2Cx)
{
    if (I2C_check_flag(LL_I2C_IsActiveFlag_STOP, I2Cx, RESET) != SUCCESS) {
        return I2C_Abort(I2Cx);
    }
    LL_I2C_ClearFlag_STOP(I2Cx);
    return SUCCESS;
}

/* size_reg_addr == 0 selects a direct read without a register address. */
static ErrorStatus I2C_Read(I2C_TypeDef *I2Cx, uint8_t slave_addr, uint8_t size_reg_addr, uint32_t reg_addr, uint8_t *bytes, uint8_t length)
{
    if (I2C_Prepare(I2Cx, slave_addr) != SUCCESS) {
        return ERROR;
    }

    if (size_reg_addr != 0U) {
        LL_I2C_HandleTransfer(I2Cx, (uint32_t)slave_addr << 1, LL_I2C_ADDRSLAVE_7BIT, size_reg_addr, LL_I2C_MODE_SOFTEND, LL_I2C_GENERATE_START_WRITE);

        for (uint8_t remaining = size_reg_addr; remaining > 0U; remaining--) {
            if (I2C_Send_Byte(I2Cx, (uint8_t)(reg_addr >> ((remaining - 1U) * 8U))) != SUCCESS) {
                return I2C_Abort(I2Cx);
            }
        }
        if (I2C_check_flag(LL_I2C_IsActiveFlag_TC, I2Cx, RESET) != SUCCESS) {
            return I2C_Abort(I2Cx);
        }
    }

    LL_I2C_HandleTransfer(I2Cx, (uint32_t)slave_addr << 1, LL_I2C_ADDRSLAVE_7BIT, length, LL_I2C_MODE_AUTOEND, (size_reg_addr == 0U) ? LL_I2C_GENERATE_START_READ : LL_I2C_GENERATE_RESTART_7BIT_READ);

    for (uint8_t i = 0; i < length; i++) {
        if (I2C_check_flag(LL_I2C_IsActiveFlag_RXNE, I2Cx, RESET) != SUCCESS) {
            return I2C_Abort(I2Cx);
        }
        bytes[i] = LL_I2C_ReceiveData8(I2Cx);
    }

    /* NBYTES/AUTOEND handles the final master NACK and STOP in hardware. */
    return I2C_Finish(I2Cx);
}

/* Write register address followed by data in one transaction. RELOAD keeps
 * START/STOP out of the middle of transfers exceeding the 8-bit NBYTES field.
 */
static ErrorStatus I2C_Write(I2C_TypeDef *I2Cx, uint8_t slave_addr, uint8_t size_reg_addr, uint32_t reg_addr, const uint8_t *data, uint32_t data_size){

    if ((data == NULL) || (data_size == 0U) || (data_size > UINT32_MAX - size_reg_addr)) {
        return ERROR;
    }

    if (I2C_Prepare(I2Cx, slave_addr) != SUCCESS) {
        return ERROR;
    }

    uint32_t remaining = data_size + size_reg_addr;
    uint32_t position = 0;
    uint32_t request = LL_I2C_GENERATE_START_WRITE;

    while (remaining > 0U) {
        uint32_t chunk = (remaining > I2C_MAX_NBYTES) ? I2C_MAX_NBYTES : remaining;
        uint32_t end_mode = (remaining > chunk) ? LL_I2C_MODE_RELOAD : LL_I2C_MODE_AUTOEND;

        LL_I2C_HandleTransfer(I2Cx, (uint32_t)slave_addr << 1, LL_I2C_ADDRSLAVE_7BIT, chunk, end_mode, request);

        for (uint32_t i = 0; i < chunk; i++, position++) {
            uint8_t value;
            if (position < size_reg_addr) {
                value = (uint8_t)(reg_addr >> ((size_reg_addr - position - 1U) * 8U));
            } else {
                value = data[position - size_reg_addr];
            }
            if (I2C_Send_Byte(I2Cx, value) != SUCCESS) {
                return I2C_Abort(I2Cx);
            }
        }

        remaining -= chunk;
        if (remaining > 0U) {
            if (I2C_check_flag(LL_I2C_IsActiveFlag_TCR, I2Cx, RESET) != SUCCESS) {
                return I2C_Abort(I2Cx);
            }
            request = LL_I2C_GENERATE_NOSTARTSTOP;
        }
    }

    return I2C_Finish(I2Cx);
}

static uint8_t I2C_Valid_Reg_Size(uint8_t size_reg_addr){
    return (size_reg_addr >= 1U) && (size_reg_addr <= 4U);
}

ErrorStatus I2C_Read_byte_directly_St(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t *data){
    uint8_t value;
    if (data == NULL) {
        return ERROR;
    }
    if (I2C_Read(I2Cx, SlaveAddr, 0U, 0U, &value, 1U) != SUCCESS) {
        return ERROR;
    }
    *data = value;
    return SUCCESS;
}

ErrorStatus I2C_Read_byte_St_ReSt(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t size_reg_addr, uint32_t reg_addr, uint8_t *data){

    uint8_t value;
    if ((data == NULL) || !I2C_Valid_Reg_Size(size_reg_addr)) {
        return ERROR;
    }
    if (I2C_Read(I2Cx, SlaveAddr, size_reg_addr, reg_addr, &value, 1U) != SUCCESS) {
        return ERROR;
    }
    *data = value;
    return SUCCESS;
}

ErrorStatus I2C_Read_word_u16_St_ReSt(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t size_reg_addr, uint32_t reg_addr, uint16_t *data){

    uint8_t bytes[2];
    if ((data == NULL) || !I2C_Valid_Reg_Size(size_reg_addr)) {
        return ERROR;
    }
    if (I2C_Read(I2Cx, SlaveAddr, size_reg_addr, reg_addr, bytes, 2U) != SUCCESS) {
        return ERROR;
    }
    *data = (uint16_t)(((uint16_t)bytes[0] << 8) | bytes[1]);
    return SUCCESS;
}

ErrorStatus I2C_Read_word_u24_St_ReSt(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t size_reg_addr, uint32_t reg_addr, uint32_t *data){

    uint8_t bytes[3];
    if ((data == NULL) || !I2C_Valid_Reg_Size(size_reg_addr)) {
        return ERROR;
    }
    if (I2C_Read(I2Cx, SlaveAddr, size_reg_addr, reg_addr, bytes, 3U) != SUCCESS) {
        return ERROR;
    }
    *data = ((uint32_t)bytes[0] << 16) | ((uint32_t)bytes[1] << 8) | bytes[2];
    return SUCCESS;
}

ErrorStatus I2C_Write_byte_directly_St(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t data){

    return I2C_Write(I2Cx, SlaveAddr, 0U, 0U, &data, 1U);
}

ErrorStatus I2C_Write_byte_St(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t size_reg_addr, uint32_t reg_addr, uint8_t data){

    if (!I2C_Valid_Reg_Size(size_reg_addr)) {
        return ERROR;
    }
    return I2C_Write(I2Cx, SlaveAddr, size_reg_addr, reg_addr, &data, 1U);
}

ErrorStatus I2C_Write_word_u16_St(I2C_TypeDef *I2Cx, uint8_t SlaveAddr,uint8_t size_reg_addr, uint32_t reg_addr, uint16_t data){

    uint8_t bytes[2] = {(uint8_t)(data >> 8), (uint8_t)data};
    if (!I2C_Valid_Reg_Size(size_reg_addr)) {
        return ERROR;
    }
    return I2C_Write(I2Cx, SlaveAddr, size_reg_addr, reg_addr, bytes, 2U);
}

ErrorStatus I2C_Write_array_u8_St(I2C_TypeDef *I2Cx, uint8_t SlaveAddr, uint8_t size_reg_addr, uint32_t reg_addr, uint8_t *data, uint32_t data_size){
	
    if (!I2C_Valid_Reg_Size(size_reg_addr)) {
        return ERROR;
    }
    return I2C_Write(I2Cx, SlaveAddr, size_reg_addr, reg_addr, data, data_size);
}
