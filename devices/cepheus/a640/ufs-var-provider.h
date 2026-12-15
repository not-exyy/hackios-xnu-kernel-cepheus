/* SPDX-License-Identifier: GPL-2.0+
 * Included by efi_disk.c only in the isolated Mi 9 archive provider.
 * Unmodified U-Boot uses synchronous SCSI, one tag, and no bounce buffer.
 */
#define VAR_DISK_FIRST 5637632ULL
#define VAR_SLOT_FIRST 2097152ULL
#define VAR_SLOT_BLOCKS 524288ULL
#define VAR_LIMIT (VAR_SLOT_FIRST + 2 * VAR_SLOT_BLOCKS)
#define VAR_BS 4096U

/* Exact little-endian GPT record 32, including both GUIDs, attributes and
 * the complete UTF-16LE name. The host test also compares all 128 bytes
 * against the geometry and GUIDs declared by the board. */
static const unsigned char var_gpt[128] = {
	0xef,0x57,0x34,0x7c,0x00,0x00,0xaa,0x11,0xaa,0x11,0x00,0x30,0x65,0x43,0xec,0xac,
	0xb0,0x6a,0xd7,0x15,0x5f,0xf0,0xfd,0x44,0xb9,0x5e,0x3d,0xf4,0x61,0x84,0x51,0x37,
	0x00,0x06,0x56,0,0,0,0,0,0xfa,0x07,0xd6,0,0,0,0,0,
	0,0,0,0,0,0,0,0,'d',0,'a',0,'r',0,'w',0,'i',0,'n',0
};

static bool var_partition(const struct blk_desc *desc, unsigned int part,
			  const struct disk_partition *p, const struct efi_partition_info *info)
{
	return desc && desc->uclass_id == UCLASS_SCSI && !desc->lun && !desc->target &&
		desc->blksz == VAR_BS && desc->lba == 14026752 && desc->part_type == PART_TYPE_EFI &&
		part == 32 && p && p->start == VAR_DISK_FIRST && p->size == 8389115 &&
		p->blksz == VAR_BS && info && info->type == PARTITION_TYPE_GPT &&
		sizeof(info->info.gpt) == sizeof(var_gpt) &&
		!memcmp(&info->info.gpt, var_gpt, sizeof(var_gpt));
}

/* Validate before converting EFI's u64 to U-Boot's 32-bit lbaint_t.
 * A request must fit one slot and the 4 MiB RX2 mailbox. */
static bool var_range(u64 relative, u64 bytes)
{
	return relative >= VAR_SLOT_FIRST && relative < VAR_LIMIT &&
		bytes && bytes <= 1024U * VAR_BS && !(bytes % VAR_BS) &&
		bytes / VAR_BS <= VAR_SLOT_BLOCKS - (relative - VAR_SLOT_FIRST) % VAR_SLOT_BLOCKS;
}

/* Only one live EFI partition write can authorize a matching WRITE(10).
 * Forget the authorization before DMA, also on rejection or early return. */
static struct {
	struct udevice *controller;
	const void *buffer;
	u64 physical, bytes;
} var_request;

bool cepheus_var_consume(struct udevice *scsi, const struct scsi_cmd *cmd);

bool cepheus_var_consume(struct udevice *scsi, const struct scsi_cmd *cmd)
{
	const unsigned char *c = cmd->cmd;
	u64 lba = ((u64)c[2] << 24) | ((u64)c[3] << 16) | ((u64)c[4] << 8) | c[5];
	u64 count = ((u64)c[7] << 8) | c[8];
	bool ok = scsi && var_request.controller == scsi &&
		!cmd->lun && !cmd->target && cmd->dma_dir == DMA_TO_DEVICE &&
		cmd->cmdlen == 10 && c[0] == SCSI_WRITE10 && c[1] == 0x08 && !c[6] && !c[9] &&
		lba >= VAR_DISK_FIRST && var_range(lba - VAR_DISK_FIRST, count * VAR_BS) &&
		lba == var_request.physical && count * VAR_BS == cmd->datalen &&
		cmd->datalen == var_request.bytes && cmd->pdata == var_request.buffer;

	var_request.controller = NULL;
	return ok;
}

static unsigned long var_write(struct efi_disk_obj *disk, u64 relative, u64 bytes, void *buffer)
{
	struct udevice *part = disk->header.dev;
	struct disk_part *data;
	struct udevice *blk, *scsi;
	unsigned long written;

	if (!part || device_get_uclass_id(part) != UCLASS_PARTITION ||
	    !var_range(relative, bytes) || !buffer || var_request.controller)
		return 0;
	data = dev_get_uclass_plat(part);
	blk = dev_get_parent(part);
	if (!blk || device_get_uclass_id(blk) != UCLASS_BLK || !data ||
	    !var_partition(dev_get_uclass_plat(blk), data->partnum, &data->gpt_part_info, &disk->info))
		return 0;
	scsi = dev_get_parent(blk);
	if (!scsi || device_get_uclass_id(scsi) != UCLASS_SCSI)
		return 0;
	var_request.controller = scsi;
	var_request.buffer = buffer;
	var_request.physical = VAR_DISK_FIRST + relative;
	var_request.bytes = bytes;
	written = disk_blk_write(part, relative, bytes / VAR_BS, buffer);
	var_request.controller = NULL;
	return written;
}
