/* LaunchCore SHA-256 on the STM32H735 HASH peripheral (replaces sha256.c). */
#include "launchcore/image.h"
#include "stm32h7xx_hal.h"

#include <stdbool.h>
#include <string.h>

#define HASH_TIMEOUT_MS 1000U

static HASH_HandleTypeDef hhash_lc;
static bool hash_failed;

/* One HASH peripheral, one accumulation at a time: the application (several
 * threads) overrides these to hold a mutex from init to final. */
__attribute__((weak)) void board_sha256_lock(void) {}
__attribute__((weak)) void board_sha256_unlock(void) {}

static void feed_blocks(launchcore_sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    while (len != 0U) {
        size_t take = sizeof(ctx->block) - ctx->used;
        if (take > len) take = len;
        memcpy(&ctx->block[ctx->used], data, take);
        ctx->used += take;
        data += take;
        len -= take;
        if (ctx->used == sizeof(ctx->block)) {
            if (HAL_HASHEx_SHA256_Accmlt(&hhash_lc, ctx->block, sizeof(ctx->block)) != HAL_OK)
                hash_failed = true;
            ctx->used = 0U;
        }
    }
}

void launchcore_sha256_init(launchcore_sha256_ctx_t *ctx)
{
    board_sha256_lock();
    memset(ctx, 0, sizeof(*ctx));
    memset(&hhash_lc, 0, sizeof(hhash_lc));
    __HAL_RCC_HASH_CLK_ENABLE();
    hhash_lc.Init.DataType = HASH_DATATYPE_8B;
    hash_failed = HAL_HASH_Init(&hhash_lc) != HAL_OK;
}

void launchcore_sha256_update(launchcore_sha256_ctx_t *ctx, const void *data, size_t len)
{
    if (ctx == NULL || (data == NULL && len != 0U) || hash_failed) {
        hash_failed = true;
        return;
    }
    ctx->len += len;
    feed_blocks(ctx, (const uint8_t *)data, len);
}

void launchcore_sha256_final(launchcore_sha256_ctx_t *ctx, uint8_t out[32])
{
    if (ctx == NULL || out == NULL || hash_failed ||
        HAL_HASHEx_SHA256_Accmlt_End(&hhash_lc, ctx->block, ctx->used, out, HASH_TIMEOUT_MS) != HAL_OK)
        memset(out, 0, 32U);
    (void)HAL_HASH_DeInit(&hhash_lc);
    board_sha256_unlock();
}

void launchcore_sha256(const void *data, size_t len, uint8_t out[32])
{
    launchcore_sha256_ctx_t ctx;
    launchcore_sha256_init(&ctx);
    launchcore_sha256_update(&ctx, data, len);
    launchcore_sha256_final(&ctx, out);
}
