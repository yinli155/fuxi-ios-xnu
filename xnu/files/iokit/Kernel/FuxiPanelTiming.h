#ifndef HAKIOS_FUXI_PANEL_TIMING_H
#define HAKIOS_FUXI_PANEL_TIMING_H

/* HS, VC0, one embedded FIFO batch. From fuxi M3_38_0c_0a timing@0/1. */
static inline void
fuxiPanelRatePacket(uint32_t hz, uint32_t (&words)[13])
{
	const uint32_t code = hz == 120 ? 0x00 : 0x08;
	const uint32_t packet[] = {
		0x40390003, 0xff5a5af0,       // DCS long write, unlock
		0x00150060 | (code << 8),    // DCS short write with parameter
		0x40390004, 0xbd3000b0,
		0x001504bd,
		0x40390004, 0xf21600b0,
		0x40390003, 0xff7001f2,
		0x00150ff7,
		0xc0390003, 0xffa5a5f0,       // last command, lock
	};
	for (unsigned i = 0; i < sizeof(packet) / sizeof(packet[0]); ++i) {
		words[i] = packet[i];
	}
}

/* HS, VC0, one embedded FIFO batch: Samsung DDIC 0x51 big-endian DBV [4..4095]. */
static inline void
fuxiPanelBrightnessPacket(uint32_t level, uint32_t (&words)[7])
{
	const uint32_t clamped = level < 4 ? 4 : (level > 4095 ? 4095 : level);
	const uint8_t hi = (uint8_t)(clamped >> 8);
	const uint8_t lo = (uint8_t)(clamped & 0xff);
	const uint32_t packet[] = {
		0x40390003u, 0xff5a5af0u,                                              // DCS long write: F0 5A 5A unlock
		0x40390003u, 0x00000051u | ((uint32_t)hi << 8) | ((uint32_t)lo << 16), // DCS long write: 51 hi lo
		0x00150ff7u,                                                           // DCS short write 1: F7 0F update
		0xc0390003u, 0xffa5a5f0u,                                              // last command: F0 A5 A5 lock
	};
	for (unsigned i = 0; i < sizeof(packet) / sizeof(packet[0]); ++i) {
		words[i] = packet[i];
	}
}

struct FuxiScanPosition {
	uint32_t frame;
	uint32_t line;
	bool stable;
};

enum class FuxiScanOverlap : uint8_t {
	Outside,
	Overlap,
	Indeterminate,
};

/* The hardware frame counter wraps modulo 2^32. Row ranges are half-open. */
static inline FuxiScanOverlap
fuxiScanOverlap(FuxiScanPosition before, FuxiScanPosition after, uint32_t firstRow, uint32_t endRow)
{
	if (!before.stable || !after.stable || firstRow >= endRow) {
		return FuxiScanOverlap::Indeterminate;
	}
	const uint32_t advanced = after.frame - before.frame;
	if (advanced == 0) {
		if (after.line < before.line) {
			return FuxiScanOverlap::Indeterminate;
		}
		return before.line < endRow && after.line >= firstRow ?
		    FuxiScanOverlap::Overlap : FuxiScanOverlap::Outside;
	}
	if (advanced == 1) {
		return before.line < endRow || after.line >= firstRow ?
		    FuxiScanOverlap::Overlap : FuxiScanOverlap::Outside;
	}
	return FuxiScanOverlap::Indeterminate;
}


struct FuxiRowScan {
	uint32_t firstFrame;
	bool known;
};

/* For a nonintersecting write, identify which scan can first read all the new rows. */
static inline FuxiRowScan
fuxiFirstWholeScan(FuxiScanPosition before, FuxiScanPosition after, uint32_t firstRow, uint32_t endRow)
{
	if (fuxiScanOverlap(before, after, firstRow, endRow) != FuxiScanOverlap::Outside) {
		return {};
	}
	return {after.frame + (after.line >= firstRow ? 1u : 0u), true};
}

enum class FuxiWholeScan : uint8_t {
	SameFrame,
	SplitFrame,
	Unknown,
};

static inline FuxiWholeScan
fuxiWholeScan(const FuxiRowScan * shares, unsigned count)
{
	FuxiRowScan first{};
	bool missing = count == 0;

	for (unsigned share = 0; share < count; ++share) {
		const auto & observed = shares[share];
		if (!observed.known) {
			missing = true;
			continue;
		}
		if (first.known && observed.firstFrame != first.firstFrame) {
			return FuxiWholeScan::SplitFrame;
		}
		first = observed;
	}
	return missing ? FuxiWholeScan::Unknown : FuxiWholeScan::SameFrame;
}

#endif
