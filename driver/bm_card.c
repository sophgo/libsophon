#include "bm_card.h"
#include "bm1684_card.h"
#include "bm1688_card.h"
#include "84x6_card.h"
#include "bm_common.h"
#include <linux/mutex.h>

#ifndef SOC_MODE
#include "bm_pcie.h"
#include "bm_attr.h"
#endif

static struct bm_card *g_bmcd[BM_MAX_CARD_NUM] = {NULL};
/*
 * Card identity for slots in g_bmcd[]. On PCIe this is domain:bus:slot of the
 * owning PCIe device (function bits masked off), so a chip whose dev_index is
 * not contiguous with its siblings is still grouped into the right card.
 */
static int g_bmcd_key[BM_MAX_CARD_NUM];
static DEFINE_MUTEX(g_bm_card_lock);

static int bm_card_bdf_key(struct bm_device_info *bmdi)
{
#ifndef SOC_MODE
	return bmdi->misc_info.domain_bdf & ~0x7;
#else
	return 0;
#endif
}

static int bm_card_get_chip_num(struct bm_device_info *bmdi)
{
#ifdef SOC_MODE
	return 1;
#else
	if (bmdi->cinfo.chip_id == 0x1682)
		return 1;
	if ((bmdi->cinfo.chip_id == 0x1684) || (bmdi->cinfo.chip_id == 0x1686))
		return bm1684_card_get_chip_num(bmdi);
	else if (bmdi->cinfo.chip_id == BM_CHIP_ID_1688)
		return bm1688_card_get_chip_num(bmdi);
	else if (bmdi->cinfo.chip_id == BM_CHIP_ID_84X6)
		return bm84x6_card_get_chip_num(bmdi);
	else
		return 1;
#endif
}

static bool bm_chip_in_card(struct bm_card *bmcd, struct bm_device_info *bmdi)
{
	int dev_index = bmdi->dev_index;

	if (dev_index < 0)
		return false;
	if (dev_index >= BM_MAX_CHIP_NUM)
		return false;

	if ((dev_index < bmcd->dev_start_index + bmcd->chip_num)
		&& (dev_index >= bmcd->dev_start_index))
		return true;
	else
		return false;
}

/* Caller must hold g_bm_card_lock. */
static struct bm_card *bmdrv_card_get_bm_card_locked(struct bm_device_info *bmdi)
{
	int i = 0;
#ifndef SOC_MODE
	int key = bm_card_bdf_key(bmdi);
#endif

	/* A chip already attached keeps its card as long as it is registered. */
	if (bmdi->bmcd != NULL) {
		for (i = 0; i < BM_MAX_CARD_NUM; i++) {
			if (g_bmcd[i] == bmdi->bmcd)
				return bmdi->bmcd;
		}
	}

	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == NULL)
			continue;
#ifndef SOC_MODE
		if (key != 0 && g_bmcd_key[i] == key)
			return g_bmcd[i];
#endif
		if (bm_chip_in_card(g_bmcd[i], bmdi) == true)
			return g_bmcd[i];
	}
	return NULL;
}

struct bm_card *bmdrv_card_get_bm_card(struct bm_device_info *bmdi)
{
	struct bm_card *bmcd;

	mutex_lock(&g_bm_card_lock);
	bmcd = bmdrv_card_get_bm_card_locked(bmdi);
	mutex_unlock(&g_bm_card_lock);
	return bmcd;
}

/*
 * Find the card a new chip should be attached to. Caller must hold
 * g_bm_card_lock. Unlike the generic lookup, a dev_index-range match is only
 * accepted when this chip's slot in that card is free, so an interleaved but
 * unrelated card cannot swallow the chip. Same-BDF functions are matched by
 * the card key first.
 */
static bool bmcd_slot_is_free_or(struct bm_card *bmcd, int chip_index,
				 struct bm_device_info *bmdi)
{
	if (chip_index < 0 || chip_index >= BM_MAX_CHIP_NUM_PER_CARD)
		return false;
	return bmcd->card_bmdi[chip_index] == NULL ||
	       bmcd->card_bmdi[chip_index] == bmdi;
}

static struct bm_card *bm_card_find_for_add_locked(struct bm_device_info *bmdi,
						   int chip_index)
{
	int i = 0;
#ifndef SOC_MODE
	int key = bm_card_bdf_key(bmdi);
#endif

	if (bmdi->bmcd != NULL) {
		for (i = 0; i < BM_MAX_CARD_NUM; i++) {
			if (g_bmcd[i] != bmdi->bmcd)
				continue;
			if (bmcd_slot_is_free_or(bmdi->bmcd, chip_index, bmdi))
				return bmdi->bmcd;
			break;
		}
	}

#ifndef SOC_MODE
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == NULL)
			continue;
		if (key != 0 && g_bmcd_key[i] == key)
			return g_bmcd[i];
	}
#endif

	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == NULL)
			continue;
		if (!bm_chip_in_card(g_bmcd[i], bmdi))
			continue;
		if (bmcd_slot_is_free_or(g_bmcd[i], chip_index, bmdi))
			return g_bmcd[i];
	}
	return NULL;
}

/* Look up a chip by its global device index (0..chip_num-1) across all cards. */
struct bm_device_info *bmdrv_get_bmdi_by_devid(int dev_index)
{
	int i, j;
	struct bm_device_info *found = NULL;

	mutex_lock(&g_bm_card_lock);
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		struct bm_card *bmcd = g_bmcd[i];

		if (bmcd == NULL)
			continue;
		for (j = 0; j < BM_MAX_CHIP_NUM_PER_CARD; j++) {
			struct bm_device_info *bmdi = bmcd->card_bmdi[j];

			if (bmdi != NULL && bmdi->dev_index == dev_index) {
				found = bmdi;
				goto out;
			}
		}
	}
out:
	mutex_unlock(&g_bm_card_lock);
	return found;
}

#ifndef SOC_MODE
static int bm_update_sc5p_mcu_bmdi_to_card(struct bm_device_info *bmdi)
{
	if ((BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_PRO) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PRO) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PLUS)) {
		if (bmdrv_sc5pro_uart_is_connect_mcu(bmdi) != 0x1)
			return -1;
		else {
			bmdi->bmcd->sc5p_mcu_bmdi = bmdi;
			return 0;
		}
	}

	bmdi->bmcd->sc5p_mcu_bmdi = NULL;
	return -1;
}
#endif

#ifndef SOC_MODE
int bm_card_update_sn(struct bm_device_info *bmdi, char *sn)
{
	if ((BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC5_PLUS) ||
		(BM1684_BOARD_TYPE(bmdi) == BOARD_TYPE_SC7_PLUS)) {
		if (bmdi->cinfo.chip_index != 0)
			return -1;
	}
	bm_get_sn(bmdi, sn);
	return 0;
}
#endif

static int bm_add_chip_to_card(struct bm_device_info *bmdi)
{
	int i = 0;
	int chip_index = 0;
	struct bm_card *bmcd = NULL;

#ifndef SOC_MODE
	if (bmdi->cinfo.chip_id == BM_CHIP_ID_1688)
		bm1688_card_get_chip_index(bmdi);
	else if (bmdi->cinfo.chip_id == BM_CHIP_ID_84X6)
		bm84x6_card_get_chip_index(bmdi);
	else
		bm1684_card_get_chip_index(bmdi);
#else
	bmdi->cinfo.chip_index = 0x0;
#endif
	chip_index = bmdi->cinfo.chip_index;
	if (chip_index < 0 || chip_index >= BM_MAX_CHIP_NUM_PER_CARD) {
		pr_err("invalid chip index %d for dev_index %d\n",
			chip_index, bmdi->dev_index);
		return -EINVAL;
	}

	mutex_lock(&g_bm_card_lock);
	bmcd = bm_card_find_for_add_locked(bmdi, chip_index);

	if (bmcd != NULL) {
		if (bmcd->card_bmdi[chip_index] == bmdi) {
			/* Already registered, nothing to do. */
			mutex_unlock(&g_bm_card_lock);
			return 0;
		}
		if (bmcd->card_bmdi[chip_index] != NULL) {
			pr_err("card %d chip %d already occupied by dev_index %d\n",
				bmcd->card_index, chip_index,
				bmcd->card_bmdi[chip_index]->dev_index);
			mutex_unlock(&g_bm_card_lock);
			return -EBUSY;
		}
		bmcd->card_bmdi[chip_index] = bmdi;
		bmcd->running_chip_num++;
		bmcd->cdma_max_payload = bmdi->memcpy_info.cdma_max_payload;
		bmdi->bmcd = bmcd;
		if (bmcd->first_probe_bmdi == NULL)
			bmcd->first_probe_bmdi = bmdi;
		mutex_unlock(&g_bm_card_lock);
#ifndef SOC_MODE
		bm_card_update_sn(bmdi, bmcd->sn);
		bm_update_sc5p_mcu_bmdi_to_card(bmdi);
#endif
		return 0;
	}

	bmcd = kzalloc(sizeof(struct bm_card), GFP_KERNEL);
	if (!bmcd) {
		pr_err("bm card alloc fail\n");
		mutex_unlock(&g_bm_card_lock);
		return -ENOMEM;
	}

	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == NULL)
			break;
	}
	if (i == BM_MAX_CARD_NUM) {
		pr_err("card not find\n");
		kfree(bmcd);
		mutex_unlock(&g_bm_card_lock);
		return -ENOSPC;
	}

	/* A chip with no live card must not inherit a stale card pointer. */
	bmdi->bmcd = NULL;
#ifndef SOC_MODE
	bm_card_update_sn(bmdi, bmcd->sn);
#endif
	bmcd->card_index = i;
	bmcd->chip_num = bm_card_get_chip_num(bmdi);
	bmcd->dev_start_index = bmdi->dev_index;
	bmcd->card_bmdi[chip_index] = bmdi;
	bmcd->first_probe_bmdi = bmdi;
	bmcd->running_chip_num = 0x1;
	bmcd->cdma_max_payload = bmdi->memcpy_info.cdma_max_payload;
	bmdi->bmcd = bmcd;
	g_bmcd_key[i] = bm_card_bdf_key(bmdi);
	g_bmcd[i] = bmcd;
#ifndef SOC_MODE
	bmcd->vfs_db = bmdrv_alloc_vfs_database(bmdi);
	bm_update_sc5p_mcu_bmdi_to_card(bmdi);
#endif
	mutex_unlock(&g_bm_card_lock);
	return 0;
}

static int bm_remove_chip_from_card(struct bm_device_info *bmdi)
{
	int i = 0;
	int j = 0;
	int live = 0;
	struct bm_card *bmcd = bmdi->bmcd;

	mutex_lock(&g_bm_card_lock);
	if (bmcd == NULL) {
		mutex_unlock(&g_bm_card_lock);
		return 0;
	}

	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == bmcd)
			break;
	}
	if (i == BM_MAX_CARD_NUM) {
		/* Card already gone; just drop the stale back pointer. */
		bmdi->bmcd = NULL;
		mutex_unlock(&g_bm_card_lock);
		return 0;
	}

	for (j = 0; j < BM_MAX_CHIP_NUM_PER_CARD; j++) {
		if (bmcd->card_bmdi[j] == bmdi) {
			bmcd->card_bmdi[j] = NULL;
			break;
		}
	}

	/* Recompute both the count and the first live chip pointer. */
	bmcd->first_probe_bmdi = NULL;
	for (j = 0; j < BM_MAX_CHIP_NUM_PER_CARD; j++) {
		if (bmcd->card_bmdi[j] == NULL)
			continue;
		live++;
		if (bmcd->first_probe_bmdi == NULL)
			bmcd->first_probe_bmdi = bmcd->card_bmdi[j];
	}
	if (bmcd->sc5p_mcu_bmdi == bmdi)
		bmcd->sc5p_mcu_bmdi = NULL;

	if (live == 0) {
		pr_info("free card %d\n", bmcd->card_index);
#ifndef SOC_MODE
		if (bmcd->vfs_db != NULL) {
			kfree(bmcd->vfs_db);
			bmcd->vfs_db = NULL;
		}
		/*
		 * Normally proc_file_deinit() of the last chip removed the
		 * shared directory already. Remove any leftover when several
		 * chips were torn down concurrently (the teardown races may
		 * each have observed another live chip).
		 */
		bmdrv_card_proc_deinit(bmcd);
#endif
		g_bmcd_key[i] = 0;
		g_bmcd[i] = NULL;
		kfree(bmcd);
	} else {
		bmcd->running_chip_num = live;
	}

	bmdi->bmcd = NULL;
	mutex_unlock(&g_bm_card_lock);
	return 0;
}

int bmdrv_card_live_chip_num(struct bm_card *bmcd)
{
	int i;
	int live = 0;

	if (bmcd == NULL)
		return -1;

	mutex_lock(&g_bm_card_lock);
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == bmcd)
			break;
	}
	if (i == BM_MAX_CARD_NUM) {
		/* Card is no longer registered; caller must not touch it. */
		mutex_unlock(&g_bm_card_lock);
		return -1;
	}
	for (i = 0; i < BM_MAX_CHIP_NUM_PER_CARD; i++) {
		if (bmcd->card_bmdi[i] != NULL)
			live++;
	}
	mutex_unlock(&g_bm_card_lock);
	return live;
}

int bmdrv_card_init(struct bm_device_info *bmdi)
{
	int ret = 0;
	int i = 0;

	if (bmdi->cinfo.platform == PALLADIUM)
		return 0;

	ret = bm_add_chip_to_card(bmdi);
	if (ret < 0) {
		pr_err("add chip to card fail\n");
		return ret;
	}

	if (bmdi->cinfo.chip_id == BM_CHIP_ID_1688
	|| bmdi->cinfo.chip_id == BM_CHIP_ID_84X6)
		return ret;


	for (i = 0; i < 17; i++)
		dev_info_write_byte(bmdi, bmdi->cinfo.dev_info.sn_reg + i, bmdi->bmcd->sn[i]);

	return ret;
}

int bmdrv_card_deinit(struct bm_device_info *bmdi)
{
	int ret = 0;

	if (bmdi->cinfo.platform == PALLADIUM)
		return 0;

	ret = bm_remove_chip_from_card(bmdi);
	if (ret < 0) {
		pr_err("remove chip from card fail\n");
		return ret;
	}

	return ret;
}

int bm_get_available_card_index(void)
{
	int i;
	int index = -1;

	mutex_lock(&g_bm_card_lock);
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == NULL) {
			index = i;
			break;
		}
	}
	mutex_unlock(&g_bm_card_lock);
	return index;
}

int bm_get_card_num_from_system(void) {
#ifdef SOC_MODE
	return 1;
#else
	int card_num = 0;
	int i = 0;

	mutex_lock(&g_bm_card_lock);
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] != NULL)
			card_num++;
	}
	mutex_unlock(&g_bm_card_lock);
	return card_num;
#endif
}

int bm_get_chip_num_from_system(void) {
#ifdef SOC_MODE
	return 1;
#else
	int chip_num = 0;
	int i = 0;

	mutex_lock(&g_bm_card_lock);
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] != NULL)
			chip_num += g_bmcd[i]->running_chip_num;
	}
	mutex_unlock(&g_bm_card_lock);
	return chip_num;
#endif
}

/*
 * TODO: BMCTL_GET_CARD_INFO reuses the kernel struct bm_card as its UAPI
 * buffer, including internal pointer fields (card_bmdi/vfs_db/...). This
 * function only fills scalar fields so no kernel pointer is exposed, but the
 * interface should be cleaned up with a dedicated scalar-only UAPI struct.
 */
int bm_get_card_info(struct bm_card *bmcd) {
	int i = 0;
	int ret = -ENODEV;

	if (bmcd == NULL)
		return -EINVAL;

	mutex_lock(&g_bm_card_lock);
	for (i = 0; i < BM_MAX_CARD_NUM; i++) {
		if (g_bmcd[i] == NULL)
			continue;
		if (bmcd->card_index == g_bmcd[i]->card_index) {
			bmcd->chip_num = g_bmcd[i]->chip_num;
			bmcd->dev_start_index = g_bmcd[i]->dev_start_index;
			ret = 0;
			break;
		}
	}
	mutex_unlock(&g_bm_card_lock);
	return ret;
}
