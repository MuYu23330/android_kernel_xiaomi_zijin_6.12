/* SPDX-License-Identifier: GPL-2.0-only */
static bool zj_target(unsigned long event, const char *cmd, u8 *target)
{
	if (event != SYS_RESTART)
		return false;
	if (cmd && !strcmp(cmd, "bootloader"))
		*target = 0x02;
	/* Android's reboot utility defaults to "shell" for plain adb reboot. */
	else if (!cmd || !*cmd || !strcmp(cmd, "shell"))
		*target = 0x20;
	else
		return false;
	return true;
}

static int zj_write_target(struct nvmem_device *provider, u8 target)
{
	struct nvmem_cell_info info = {
		.offset = 0x48, .bytes = 1, .bit_offset = 1, .nbits = 7,
	};
	u8 readback;
	int ret;

	/* The NVMEM core shifts this logical value and preserves bit zero. */
	ret = nvmem_device_cell_write(provider, &info, &target);
	if (ret != sizeof(target))
		return ret < 0 ? ret : -EIO;
	ret = nvmem_device_cell_read(provider, &info, &readback);
	if (ret < 0)
		return ret;
	return ret == 1 && readback == target ? 0 : -EIO;
}
