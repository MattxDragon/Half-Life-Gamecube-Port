#include <stdint.h>

typedef void (*os_report_fn)(const char *, ...);
typedef int  (*app_main_fn)(void **dst, uint32_t *size, uint32_t *offset);
typedef void (*app_init_fn)(os_report_fn);
typedef void *(*app_close_fn)(void);

#define DOL_DISC_OFFSET 0x20000U

/*
 * The DOL header is DMA'd into this buffer inside the apploader's own image
 * (loaded at 0x81200000). It used to go to 0x81300000, but that is where the
 * real IPL (BS2) runs: with the BIOS enabled the read overwrote the running IPL
 * and it reported "The disc could not be read". Dolphin's skip-IPL boot has
 * nothing there, which is why only BIOS boots failed. DVD DMA needs a 32-byte
 * aligned destination and a length that is a multiple of 32.
 */
static uint32_t g_dolhdr[64] __attribute__((aligned(32)));
#define DOL_HDR_ADDR    ((uintptr_t)g_dolhdr)

/*
 * What the IPL needs from an apploader besides the DOL. BS2 zeroes low memory
 * before booting, then after main() returns 0 it:
 *   - reads the country code from the bi2 pointed to by 0x800000F4
 *     (USA IPL: country must be 1), and
 *   - loads opening.bnr through the FST at 0x80000038 / 0x8000003C.
 * Missing either, it reports "The disc could not be read". All three buffers
 * live in the apploader's own space (0x812xxxxx), which BS2 leaves alone; the
 * game does not use them after boot.
 */
#define FST_MAX 0x400U
static uint8_t g_boothdr[0x440] __attribute__((aligned(32)));
static uint8_t g_bi2[0x2000] __attribute__((aligned(32)));
static uint8_t g_fst[FST_MAX] __attribute__((aligned(32)));

#define LOWMEM_U32(a) (*(volatile uint32_t *)(uintptr_t)(a))

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static volatile uint32_t g_state = 0;
static volatile uint32_t g_section = 0;
static os_report_fn g_report = 0;

static void sync_cache_range(void *addr, uint32_t len)
{
	uintptr_t start = ((uintptr_t)addr) & ~31U;
	uintptr_t end = ((uintptr_t)addr + len + 31U) & ~31U;
	uintptr_t p;

	for (p = start; p < end; p += 32U)
		__asm__ volatile("dcbst 0, %0" : : "r"(p) : "memory");
	__asm__ volatile("sync" ::: "memory");

	for (p = start; p < end; p += 32U)
		__asm__ volatile("icbi 0, %0" : : "r"(p) : "memory");
	__asm__ volatile("isync" ::: "memory");
}

static void apploader_init(os_report_fn report)
{
	g_report = report;
	g_state = 10;
	g_section = 0;
	if (g_report)
		g_report("Half-Life GC Apploader\n");
}

static int apploader_main(void **dst, uint32_t *size, uint32_t *offset)
{
	const volatile uint32_t *hdr = (const volatile uint32_t *)DOL_HDR_ADDR;

	/* g_state: 10 boot header, 11 bi2, 12 FST, 0 DOL header, 1 sections, 2 done */
	if (g_state == 10) {
		*dst = g_boothdr;
		*size = sizeof(g_boothdr);
		*offset = 0;
		g_state = 11;
		return 1;
	}
	if (g_state == 11) {
		*dst = g_bi2;
		*size = sizeof(g_bi2);
		*offset = 0x440U;
		g_state = 12;
		return 1;
	}
	if (g_state == 12) {
		uint32_t fst_off = be32(&g_boothdr[0x424]);
		uint32_t fst_size = be32(&g_boothdr[0x428]);

		LOWMEM_U32(0x800000F4) = (uint32_t)(uintptr_t)g_bi2;
		g_state = 0;
		if (fst_off != 0U && fst_size != 0U && fst_size <= FST_MAX) {
			LOWMEM_U32(0x80000038) = (uint32_t)(uintptr_t)g_fst;
			LOWMEM_U32(0x8000003C) = FST_MAX;
			*dst = g_fst;
			*size = (fst_size + 31U) & ~31U;
			*offset = fst_off;
			return 1;
		}
		if (g_report)
			g_report("apploader: no usable FST\n");
	}
	if (g_state == 0) {
		*dst = (void *)DOL_HDR_ADDR;
		*size = 0x100U;
		*offset = DOL_DISC_OFFSET;
		g_state = 1;
		return 1;
	}

	while (g_section < 18U) {
		uint32_t i = g_section++;
		uint32_t sec_off  = hdr[i];
		uint32_t sec_addr = hdr[18U + i];
		uint32_t sec_size = hdr[36U + i];

		if (sec_size != 0U && sec_addr != 0U) {
			*dst = (void *)sec_addr;
			*size = (sec_size + 31U) & ~31U;
			*offset = DOL_DISC_OFFSET + sec_off;
			return 1;
		}
	}

	if (g_state == 1) {
		uint32_t bss_addr = hdr[54U];
		uint32_t bss_size = hdr[55U];
		if (bss_addr != 0U && bss_size != 0U) {
			volatile uint8_t *p = (volatile uint8_t *)bss_addr;
			for (uint32_t b = 0; b < bss_size; b++)
				p[b] = 0;
			sync_cache_range((void *)bss_addr, bss_size);
		}
		for (uint32_t i = 0; i < 18U; i++) {
			uint32_t addr = hdr[18U + i];
			uint32_t len = hdr[36U + i];
			if (len != 0U && addr != 0U)
				sync_cache_range((void *)addr, len);
		}
		g_state = 2;
	}

	return 0;
}

static void *apploader_close(void)
{
	const volatile uint32_t *hdr = (const volatile uint32_t *)DOL_HDR_ADDR;
	return (void *)hdr[56U];
}

__attribute__((section(".text.entry")))
void apploader_entry(app_init_fn *init, app_main_fn *main_fn, app_close_fn *close_fn)
{
	*init = apploader_init;
	*main_fn = apploader_main;
	*close_fn = apploader_close;
}
