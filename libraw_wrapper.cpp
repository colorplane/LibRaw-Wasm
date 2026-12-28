#include <atomic>
#include <vector>
#include <string>
#include <stdexcept>
#include <iostream>
#include <cstring>
#include <cmath>
#include <memory>
#include <limits>

// Emscripten Embind
#include <emscripten/bind.h>
#include <emscripten/emscripten.h>
#include <emscripten/threading.h>
#include <wasm_simd128.h>

// LibRaw includes
#include "libraw/libraw.h"
#include "libraw/libraw_parallel.h"

#if defined(USE_JPEG)
#include <jpeglib.h>
#endif

using namespace emscripten;

namespace {
constexpr size_t INPUT_AVAILABLE = 0;
constexpr size_t INPUT_STATE = 1;
constexpr size_t INPUT_EPOCH = 2;
constexpr size_t INPUT_FINAL_SIZE = 3;
constexpr size_t INPUT_CONTROL_WORDS = 4;

enum IncrementalInputState : uint32_t {
	INPUT_STREAMING = 0,
	INPUT_COMPLETE = 1,
	INPUT_ABORTED = 2,
	INPUT_FAILED = 3
};

class IncrementalDatastream final : public LibRaw_abstract_datastream {
public:
	IncrementalDatastream(
		unsigned char* bytes,
		size_t capacity,
		size_t expectedSize,
		uint32_t* control
	) : bytes_(bytes),
		capacity_(capacity),
		expectedSize_(expectedSize),
		control_(control) {}

	int valid() override {
		return bytes_ && control_ && capacity_ > 0;
	}

	const unsigned char* read_buffer(size_t bytes) override {
		if (position_ > capacity_ || bytes > capacity_ - position_) return nullptr;
		const size_t available = waitFor(position_ + bytes);
		if (position_ > available || bytes > available - position_) return nullptr;
		const unsigned char* result = bytes_ + position_;
		position_ += bytes;
		return result;
	}

	int read(void* target, size_t itemSize, size_t itemCount) override {
		if (!itemSize || !itemCount) return 0;
		if (itemCount > std::numeric_limits<size_t>::max() / itemSize) {
			throw std::runtime_error("LibRaw incremental input read overflow");
		}
		const size_t requested = itemSize * itemCount;
		const size_t logicalSize = currentLogicalSize();
		if (position_ >= logicalSize) return 0;
		const size_t wanted = std::min(requested, logicalSize - position_);
		const size_t available = waitFor(position_ + wanted);
		if (position_ >= available) return 0;
		const size_t copied = std::min(wanted, available - position_);
		std::memmove(target, bytes_ + position_, copied);
		position_ += copied;
		return static_cast<int>((copied + itemSize - 1) / itemSize);
	}

	int seek(INT64 offset, int whence) override {
		const size_t logicalSize = currentLogicalSize();
		INT64 next = 0;
		switch (whence) {
		case SEEK_SET:
			next = offset;
			break;
		case SEEK_CUR:
			next = static_cast<INT64>(position_) + offset;
			break;
		case SEEK_END:
			next = static_cast<INT64>(logicalSize) + offset;
			break;
		default:
			return -1;
		}
		if (next < 0) next = 0;
		if (static_cast<uint64_t>(next) > logicalSize) {
			next = static_cast<INT64>(logicalSize);
		}
		position_ = static_cast<size_t>(next);
		return 0;
	}

	INT64 tell() override {
		return static_cast<INT64>(position_);
	}

	INT64 size() override {
		return static_cast<INT64>(currentLogicalSize());
	}

	int get_char() override {
		unsigned char value = 0;
		return read(&value, 1, 1) == 1 ? value : -1;
	}

	char* gets(char* output, int outputSize) override {
		if (!output || outputSize < 1) return nullptr;
		int written = 0;
		while (written < outputSize - 1) {
			const int value = get_char();
			if (value < 0) break;
			output[written++] = static_cast<char>(value);
			if (value == '\n') break;
		}
		output[written] = '\0';
		return written ? output : nullptr;
	}

	int scanf_one(const char* format, void* output) override {
		if (!format || !output) return 0;
		const size_t originalPosition = position_;
		char scanBuffer[25] = {};
		const int items = read(scanBuffer, 1, 24);
		position_ = originalPosition;
		if (items < 1) return 0;
		const int result = std::sscanf(scanBuffer, format, output);
		if (result > 0) {
			int consumed = 0;
			while (position_ < currentLogicalSize() && consumed <= 24) {
				const int value = get_char();
				++consumed;
				if (value <= 0 || value == ' ' || value == '\t' || value == '\n') break;
			}
		}
		return result;
	}

	int eof() override {
		const uint32_t state = atomicLoad(INPUT_STATE);
		if (state == INPUT_ABORTED) throw std::runtime_error("LibRaw incremental input aborted");
		if (state == INPUT_FAILED) throw std::runtime_error("LibRaw incremental input failed");
		return state == INPUT_COMPLETE && position_ >= finalSize();
	}

	int jpeg_src(void* jpegData) override {
#if defined(USE_JPEG)
		const size_t total = waitForCompletion();
		if (position_ > total) return -1;
		jpeg_mem_src(
			static_cast<j_decompress_ptr>(jpegData),
			bytes_ + position_,
			static_cast<unsigned long>(total - position_)
		);
		return 0;
#else
		(void)jpegData;
		return -1;
#endif
	}

private:
	unsigned char* bytes_ = nullptr;
	size_t capacity_ = 0;
	size_t expectedSize_ = 0;
	uint32_t* control_ = nullptr;
	size_t position_ = 0;

	uint32_t atomicLoad(size_t index) const {
		return __atomic_load_n(control_ + index, __ATOMIC_ACQUIRE);
	}

	size_t availableSize() const {
		return std::min(capacity_, static_cast<size_t>(atomicLoad(INPUT_AVAILABLE)));
	}

	size_t finalSize() const {
		return std::min(capacity_, static_cast<size_t>(atomicLoad(INPUT_FINAL_SIZE)));
	}

	void checkState(uint32_t state) const {
		if (state == INPUT_ABORTED) {
			throw std::runtime_error("LibRaw incremental input aborted");
		}
		if (state == INPUT_FAILED) {
			throw std::runtime_error("LibRaw incremental input failed");
		}
	}

	void waitForChange(uint32_t epoch) const {
		emscripten_futex_wait(control_ + INPUT_EPOCH, epoch, INFINITY);
	}

	size_t waitFor(size_t requiredExclusive) const {
		const size_t boundedRequired = std::min(requiredExclusive, capacity_);
		for (;;) {
			const uint32_t state = atomicLoad(INPUT_STATE);
			checkState(state);
			const size_t available = availableSize();
			if (available >= boundedRequired || state == INPUT_COMPLETE) return available;
			const uint32_t epoch = atomicLoad(INPUT_EPOCH);
			if (availableSize() >= boundedRequired || atomicLoad(INPUT_STATE) != INPUT_STREAMING) {
				continue;
			}
			waitForChange(epoch);
		}
	}

	size_t waitForCompletion() const {
		for (;;) {
			const uint32_t state = atomicLoad(INPUT_STATE);
			checkState(state);
			if (state == INPUT_COMPLETE) return finalSize();
			const uint32_t epoch = atomicLoad(INPUT_EPOCH);
			if (atomicLoad(INPUT_STATE) != INPUT_STREAMING) continue;
			waitForChange(epoch);
		}
	}

	size_t currentLogicalSize() const {
		const uint32_t state = atomicLoad(INPUT_STATE);
		checkState(state);
		if (state == INPUT_COMPLETE) return finalSize();
		if (expectedSize_) return std::min(expectedSize_, capacity_);
		// A random-access decoder cannot know the meaning of SEEK_END until EOF.
		// Unknown-length streams still begin decoder construction immediately,
		// then block here until the producer publishes the actual final size.
		return waitForCompletion();
	}
};

// Runs an operation over rows in small blocks. Cores differ in speed and are
// shared with the browser, so equal bands would all wait for the slowest one.
template <typename Operation>
unsigned parallelBlocks(unsigned rows, size_t bytes, const Operation &operation) {
	constexpr unsigned blockRows = 16;
	std::atomic<unsigned> next{0};
	return libraw_parallel_rows(rows, bytes, [&](unsigned, unsigned) {
		for (unsigned first; (first = next.fetch_add(blockRows)) < rows;) {
			operation(first, std::min(rows, first + blockRows));
		}
	});
}

// Four interleaved samples of the reduced mosaic: red, green, blue, mono.
constexpr unsigned MOSAIC_CHANNELS = 4;

// An exact half-size X-Trans mosaic repeats every three output cells, because
// the filter array repeats every six photosites. Each channel averages one to
// three of the cell's four photosites; mono, and a channel the cell does not
// contain, average all four.
struct XtransHalfCell {
	v128_t masks[4];
	v128_t counts;
};

void xtransHalfCell(const char (&pattern)[6][6], unsigned row, unsigned column, XtransHalfCell &cell) {
	int32_t masks[4][4] = {};
	float counts[4] = {};
	for (unsigned channel = 0; channel < 4; ++channel) {
		for (unsigned site = 0; site < 4; ++site) {
			const bool used = channel == 3 ||
				unsigned(pattern[row * 2 + site / 2][column * 2 + (site & 1)]) == channel;
			masks[site][channel] = used ? -1 : 0;
			counts[channel] += used;
		}
	}
	for (unsigned channel = 0; channel < 3; ++channel) {
		if (counts[channel]) continue;
		counts[channel] = 4;
		for (auto &mask : masks) mask[channel] = -1;
	}
	for (unsigned site = 0; site < 4; ++site) cell.masks[site] = wasm_v128_load(masks[site]);
	cell.counts = wasm_v128_load(counts);
}

inline v128_t xtransHalfPixel(const XtransHalfCell &cell, const uint16_t *row0, const uint16_t *row1) {
	const v128_t sum = wasm_i32x4_add(
		wasm_i32x4_add(wasm_v128_and(wasm_i32x4_splat(row0[0]), cell.masks[0]),
			wasm_v128_and(wasm_i32x4_splat(row0[1]), cell.masks[1])),
		wasm_i32x4_add(wasm_v128_and(wasm_i32x4_splat(row1[0]), cell.masks[2]),
			wasm_v128_and(wasm_i32x4_splat(row1[1]), cell.masks[3])));
	// The sums stay below 2^18, so a float quotient truncates like integers.
	return wasm_u32x4_trunc_sat_f32x4(wasm_f32x4_div(wasm_f32x4_convert_i32x4(sum), cell.counts));
}

void xtransHalfRow(const XtransHalfCell (&cells)[3], const uint16_t *row0, const uint16_t *row1,
	unsigned width, uint16_t *output) {
	unsigned x = 0;
	for (; x + 6 <= width; x += 6, row0 += 12, row1 += 12, output += 24) {
		for (unsigned pair = 0; pair < 3; ++pair) {
			const unsigned i = pair * 2;
			wasm_v128_store(output + i * 4, wasm_u16x8_narrow_i32x4(
				xtransHalfPixel(cells[i % 3], row0 + i * 2, row1 + i * 2),
				xtransHalfPixel(cells[(i + 1) % 3], row0 + i * 2 + 2, row1 + i * 2 + 2)));
		}
	}
	for (; x < width; ++x, row0 += 2, row1 += 2, output += 4) {
		const v128_t pixel = xtransHalfPixel(cells[x % 3], row0, row1);
		wasm_v128_store64_lane(output, wasm_u16x8_narrow_i32x4(pixel, pixel), 0);
	}
}

// The caller's shadow-color correction. Its reference implementation is
// rawMosaicColorRow() in Colorplane's rawMosaicChroma.ts: both must return the
// same samples, so keep every floating-point operation in the same order.
// Only Bayer plans carry per-channel offsets.
struct MosaicChromaPlan {
	int left, top, right, bottom;
	int black, white;
	bool xtrans;
	double noise, redGain, blueGain;
	int offsets[3];
	int radius;
};

// Math.round(), including its result just below one half.
inline double roundLikeJs(double value) {
	const double up = std::ceil(value);
	return up - 0.5 > value ? up - 1 : up;
}

inline uint16_t chromaSample(double value, int white) {
	return uint16_t(roundLikeJs(std::min(double(white), std::max(0.0, value))));
}

inline bool xtransGreenOnly(const uint16_t *pixel) {
	return pixel[0] == pixel[1] && pixel[2] == pixel[1] && pixel[3] == pixel[1];
}

void fillXtransGreenCell(const uint16_t *pixel, ptrdiff_t stride, int x, int y,
	const MosaicChromaPlan &plan, uint16_t *output) {
	const int g = pixel[1], black = plan.black;
	double red = 0, green = 0, blue = 0;
	for (int dy = -1; dy <= 1; ++dy) {
		if (y + dy < plan.top || y + dy >= plan.bottom) continue;
		for (int dx = -1; dx <= 1; ++dx) {
			if (x + dx < plan.left || x + dx >= plan.right || (!dx && !dy)) continue;
			const uint16_t *near = pixel + (dy * stride + dx) * ptrdiff_t(MOSAIC_CHANNELS);
			const double weight = 1 / (1 + double(std::abs(int(near[1]) - g)) / (g - black));
			red += weight * (int(near[0]) - black);
			green += weight * (int(near[1]) - black);
			blue += weight * (int(near[2]) - black);
		}
	}
	if (green > 0) {
		const double scale = (g - black) / green;
		output[0] = chromaSample(black + std::max(0.0, red * scale), plan.white);
		output[2] = chromaSample(black + std::max(0.0, blue * scale), plan.white);
	}
}

// Sums the red, green and blue samples, and the number, of the neighbors whose
// green sample lies within the noise of this pixel's.
inline void similarNeighbors(const uint16_t *pixel, ptrdiff_t stride, int limit, int firstRow, int lastRow,
	int firstColumn, int lastColumn, bool xtrans, int (&sums)[4]) {
	const int low = std::max(0, pixel[1] - limit);
	const int span = std::min(65535, pixel[1] + limit) - low;
	if (!xtrans && firstColumn == -2 && lastColumn == 2) {
		// Loaded, not constant: the engine then keeps the table in a register.
		alignas(16) static const uint8_t greenLanes[16] = {2, 3, 2, 3, 2, 3, 2, 3, 10, 11, 10, 11, 10, 11, 10, 11};
		const v128_t greens = wasm_v128_load(greenLanes);
		const v128_t lows = wasm_u16x8_splat(uint16_t(low)), spans = wasm_u16x8_splat(uint16_t(span));
		const auto similar = [&](v128_t samples) {
			return wasm_u16x8_le(wasm_i16x8_sub(wasm_i8x16_swizzle(samples, greens), lows), spans);
		};
		v128_t total = wasm_i32x4_splat(0), matches = total;
		for (int dy = firstRow; dy <= lastRow; ++dy) {
			const uint16_t *near = pixel + (dy * stride - 2) * ptrdiff_t(MOSAIC_CHANNELS);
			// Five pixels: two pairs, and the last one in the lower half.
			v128_t first = wasm_v128_load(near), second = wasm_v128_load(near + 8);
			v128_t last = wasm_v128_load64_zero(near + 16);
			const v128_t keepFirst = similar(first), keepSecond = similar(second), keepLast = similar(last);
			first = wasm_v128_and(first, keepFirst);
			second = wasm_v128_and(second, keepSecond);
			last = wasm_v128_and(last, keepLast);
			total = wasm_i32x4_add(wasm_i32x4_add(total, wasm_u32x4_extend_low_u16x8(last)), wasm_i32x4_add(
				wasm_i32x4_add(wasm_u32x4_extend_low_u16x8(first), wasm_u32x4_extend_high_u16x8(first)),
				wasm_i32x4_add(wasm_u32x4_extend_low_u16x8(second), wasm_u32x4_extend_high_u16x8(second))));
			// A match is -1 in every lane. Lane 0 counts columns 1, 3 and 5; lane 4 counts 2 and 4.
			matches = wasm_i16x8_add(matches, wasm_i16x8_add(wasm_i16x8_add(keepFirst, keepSecond),
				wasm_i64x2_replace_lane(keepLast, 1, 0)));
		}
		wasm_v128_store(sums, total);
		sums[3] = -(wasm_i16x8_extract_lane(matches, 0) + wasm_i16x8_extract_lane(matches, 4));
		return;
	}
	std::fill(std::begin(sums), std::end(sums), 0);
	for (int dy = firstRow; dy <= lastRow; ++dy) {
		for (int dx = firstColumn; dx <= lastColumn; ++dx) {
			const uint16_t *near = pixel + (dy * stride + dx) * ptrdiff_t(MOSAIC_CHANNELS);
			if (unsigned(near[1] - low) > unsigned(span) || (xtrans && xtransGreenOnly(near))) continue;
			for (unsigned channel = 0; channel < 3; ++channel) sums[channel] += near[channel];
			++sums[3];
		}
	}
}

// `source` points at the first sample of row `y` of the untouched mosaic, with
// `radius` valid rows around it inside the plan's area.
void correctMosaicChroma(const uint16_t *source, ptrdiff_t stride, int y,
	const MosaicChromaPlan &plan, uint16_t *output) {
	std::memcpy(output, source, size_t(stride) * MOSAIC_CHANNELS * sizeof(uint16_t));
	if (y < plan.top || y >= plan.bottom) return;
	const int black = plan.black, white = plan.white;
	const double noise = plan.noise, redGain = plan.redGain, blueGain = plan.blueGain;
	const int redOffset = plan.offsets[0], greenOffset = plan.offsets[1], blueOffset = plan.offsets[2];
	const bool offsets = redOffset || greenOffset || blueOffset;
	const int firstRow = std::max(plan.top - y, -2), lastRow = std::min(plan.bottom - 1 - y, 2);
	for (int x = plan.left; x < plan.right; ++x) {
		const uint16_t *pixel = source + size_t(x) * MOSAIC_CHANNELS;
		uint16_t *result = output + size_t(x) * MOSAIC_CHANNELS;
		if (offsets) for (unsigned channel = 0; channel < 3; ++channel) {
			if (pixel[channel] < white) result[channel] = uint16_t(std::max(0, pixel[channel] - plan.offsets[channel]));
		}
		if (plan.xtrans && xtransGreenOnly(pixel) && pixel[1] > black && pixel[1] < white) {
			fillXtransGreenCell(pixel, stride, x, y, plan, result);
			continue;
		}
		if (!(noise > 0) || pixel[0] >= white || pixel[1] >= white || pixel[2] >= white) continue;
		const int r = pixel[0] - redOffset, g = pixel[1] - greenOffset, b = pixel[2] - blueOffset;
		const double level = ((r - black) * redGain + 2 * (g - black) + (b - black) * blueGain) / 4;
		if (level >= 20 * noise) continue;
		const double signal = std::max(0.0, level);
		int sums[4];
		// Samples are integers, so the integer part of the limit is enough.
		similarNeighbors(pixel, stride, int(std::min(65535.0, 4 * noise + signal * .5)), firstRow, lastRow,
			std::max(plan.left - x, -2), std::min(plan.right - 1 - x, 2), plan.xtrans, sums);
		const int count = sums[3];
		if (!count) continue;
		const double red = sums[0] - count * (redOffset + black);
		const double green = sums[1] - count * (greenOffset + black);
		const double blue = sums[2] - count * (blueOffset + black);
		const double mean = (red * redGain + 2 * green + blue * blueGain) / (4 * count);
		const double spread = std::max(std::abs(red * redGain - green), std::abs(blue * blueGain - green)) / count;
		const double confidence = std::min(1.0, std::min(std::max(0.0, mean / noise),
			std::max(mean / (6 * noise), spread / (3 * noise))));
		const double scale = mean > 0 ? confidence * signal / (mean * count) : 0;
		const double gray = (1 - confidence) * signal;
		const double t = std::min(1.0, std::max(0.0, (level / noise - 4) / 16));
		const double blend = 1 - t * t * (3 - 2 * t);
		result[0] = chromaSample(r + blend * (black + red * scale + gray / redGain - r), white);
		result[1] = chromaSample(g + blend * (black + green * scale + gray - g), white);
		result[2] = chromaSample(b + blend * (black + blue * scale + gray / blueGain - b), white);
	}
}
}

class WASMLibRaw {
public:
	WASMLibRaw() {
		processor_ = new LibRaw();
	}

	~WASMLibRaw() {
		if (processor_) {
			cleanupParamsStrings();
            processor_->recycle();
			incrementalStream_.reset();
			incrementalBuffer_.reset();
			delete processor_;
			processor_ = nullptr;
		}
	}

	void open(val jsBuffer, val settings) {
		if (!processor_) {
			throw std::runtime_error("LibRaw not initialized");
		}
		resetIncrementalInput();
        // Release previous values, if any
        processor_->recycle();
        isUnpacked = false;
		isProcessed = false;

		applySettings(settings);

		const double copyStart = emscripten_get_now();
		copyInputToNativeBuffer(jsBuffer);
		inputCopyMs = emscripten_get_now() - copyStart;
		openNativeBuffer();
	}

	// Returns the native input buffer for the caller to fill before openInput().
	val allocateInput(unsigned size) {
		if (!processor_) {
			throw std::runtime_error("LibRaw not initialized");
		}
		resetIncrementalInput();
		isUnpacked = false;
		isProcessed = false;
		inputCopyMs = 0;
		// If reading fails, queued calls must find no trace of the previous file.
		processor_->recycle();
		buffer.reset();
		bufferSize = size;
		buffer.reset(new uint8_t[size]);
		return val(typed_memory_view(bufferSize, buffer.get()));
	}

	void openInput(val settings) {
		if (!processor_ || !buffer) {
			throw std::runtime_error("LibRaw input was not allocated");
		}
		applySettings(settings);
		openNativeBuffer();
	}

	val beginIncrementalInput(unsigned capacity, unsigned expectedSize, val settings) {
		if (!processor_) {
			throw std::runtime_error("LibRaw not initialized");
		}
		if (!capacity || expectedSize > capacity) {
			throw std::runtime_error("Invalid LibRaw incremental input capacity");
		}
		resetIncrementalInput();
		processor_->recycle();
		buffer.reset();
		bufferSize = 0;
		inputCopyMs = 0;
		identifyMs = 0;
		isUnpacked = false;
		isProcessed = false;
		applySettings(settings);

		incrementalBuffer_.reset(new unsigned char[capacity]);
		incrementalCapacity_ = capacity;
		incrementalExpectedSize_ = expectedSize;
		for (size_t index = 0; index < INPUT_CONTROL_WORDS; ++index) {
			__atomic_store_n(incrementalControl_ + index, 0u, __ATOMIC_RELEASE);
		}
		incrementalStream_.reset(new IncrementalDatastream(
			incrementalBuffer_.get(),
			incrementalCapacity_,
			incrementalExpectedSize_,
			incrementalControl_
		));

		val result = val::object();
		result.set("bufferOffset", static_cast<unsigned>(
			reinterpret_cast<uintptr_t>(incrementalBuffer_.get())
		));
		result.set("controlOffset", static_cast<unsigned>(
			reinterpret_cast<uintptr_t>(incrementalControl_)
		));
		result.set("capacity", capacity);
		result.set("expectedSize", expectedSize);
		// Embind does not guarantee that Module.HEAPU8 is exported. Return a
		// temporary view so worker.js can publish the underlying shared WASM
		// memory without copying or transferring it.
		result.set(
			"sharedView",
			val(typed_memory_view(capacity, incrementalBuffer_.get()))
		);
		return result;
	}

	void openIncrementalInput() {
		if (!processor_ || !incrementalStream_) {
			throw std::runtime_error("LibRaw incremental input was not initialized");
		}
		const int ret = processor_->open_datastream(incrementalStream_.get());
		if (ret != LIBRAW_SUCCESS) {
			throw std::runtime_error(
				"LibRaw: open_datastream() failed with code " + std::to_string(ret)
			);
		}
	}

	void resetIncrementalInput() {
		if (processor_) processor_->recycle();
		incrementalStream_.reset();
		incrementalBuffer_.reset();
		incrementalCapacity_ = 0;
		incrementalExpectedSize_ = 0;
		for (size_t index = 0; index < INPUT_CONTROL_WORDS; ++index) {
			__atomic_store_n(incrementalControl_ + index, 0u, __ATOMIC_RELEASE);
		}
	}

	val metadata(bool fullOutput=false) {
		if (!processor_) {
			return val::undefined();
		}

		val meta = val::object();
		// --------------------------------------------------------------------
		// 1) Basic fields: sizes, camera info, etc.
		// --------------------------------------------------------------------
		unsigned orientedWidth  = processor_->imgdata.sizes.width;
		unsigned orientedHeight = processor_->imgdata.sizes.height;
		int flipCode = processor_->imgdata.sizes.flip;  // 0..7
		if (flipCode == 5 || flipCode == 6 || flipCode == 7) {// rotations of 90/270:
			std::swap(orientedWidth, orientedHeight);
		}
		meta.set("width",       orientedWidth);
		meta.set("height",      orientedHeight);
		meta.set("raw_width",   processor_->imgdata.sizes.raw_width);
		meta.set("raw_height",  processor_->imgdata.sizes.raw_height);
		meta.set("top_margin",  processor_->imgdata.sizes.top_margin);
		meta.set("left_margin", processor_->imgdata.sizes.left_margin);
		meta.set("flip",        flipCode); // EXIF orientation 0..7

		// Basic camera info
		meta.set("camera_make",  std::string(processor_->imgdata.idata.make));
		meta.set("camera_model", std::string(processor_->imgdata.idata.model));

		// EXIF-like data
		meta.set("iso_speed",  processor_->imgdata.other.iso_speed);
		meta.set("shutter",	processor_->imgdata.other.shutter);
		meta.set("aperture",   processor_->imgdata.other.aperture);
		meta.set("focal_len",  processor_->imgdata.other.focal_len);
		meta.set("timestamp",  double(processor_->imgdata.other.timestamp));
		meta.set("shot_order", processor_->imgdata.other.shot_order);
		meta.set("desc",	   std::string(processor_->imgdata.other.desc));
		meta.set("artist",	 std::string(processor_->imgdata.other.artist));

		// GPS data
		val gpsData = val::object();

		val latitudeArr = val::array();
		for (int i = 0; i < 3; i++) {
			latitudeArr.set(i, processor_->imgdata.other.parsed_gps.latitude[i]);
		}
		gpsData.set("latitude", latitudeArr);

		val longitudeArr = val::array();
		for (int i = 0; i < 3; i++) {
			longitudeArr.set(i, processor_->imgdata.other.parsed_gps.longitude[i]);
		}
		gpsData.set("longitude", longitudeArr);
		gpsData.set("altitude", processor_->imgdata.other.parsed_gps.altitude);

		// GPS reference / hemisphere indicators from LibRaw parsed_gps.
		// latref/longref are 'N'/'S','E'/'W'; gpsstatus is 'A'/'V'; altref is 0/1.
		// Emit single-char strings (null when unset) instead of raw char codes.
		auto charRef = [](char ch) -> val {
			return ch ? val(std::string(1, ch)) : val::null();
		};
		const libraw_gps_info_t &gps = processor_->imgdata.other.parsed_gps;
		gpsData.set("latref",    charRef(gps.latref));
		gpsData.set("longref",   charRef(gps.longref));
		gpsData.set("altref",    static_cast<int>(gps.altref));
		gpsData.set("gpsstatus", charRef(gps.gpsstatus));
		gpsData.set("gpsparsed", static_cast<bool>(gps.gpsparsed));

		meta.set("gps_data", gpsData);

		// Thumbnail info
		meta.set("thumb_width",  processor_->imgdata.thumbnail.twidth);
		meta.set("thumb_height", processor_->imgdata.thumbnail.theight);
		// Cast enum to int so we don't need to register it
		meta.set("thumb_format",
				static_cast<int>(processor_->imgdata.thumbnail.tformat));

		if(fullOutput) {
			// --------------------------------------------------------------------
			// 2) Color data (imgdata.color)
			// --------------------------------------------------------------------
			const libraw_colordata_t &c = processor_->imgdata.color;
			val colorData = val::object();

			colorData.set("black",		 c.black);
			// unpack() leaves repeating black levels and the IIQ pedestal
			// for raw2image(). Mosaic clients need these before processing.
			const uint64_t cells = uint64_t(c.cblack[4]) * c.cblack[5];
			const unsigned count = 6 + (cells <= LIBRAW_CBLACK_SIZE - 6 ? unsigned(cells) : 0);
			val cblack = val::array();
			for (unsigned i = 0; i < count; ++i)
				cblack.set(i, c.cblack[i]);
			colorData.set("cblack", cblack);
			colorData.set("phase_one_black", c.phase_one_data.t_black);
			colorData.set("data_maximum",  c.data_maximum);
			colorData.set("maximum",	   c.maximum);
			colorData.set("fmaximum",	  c.fmaximum);
			colorData.set("fnorm",		 c.fnorm);

			{
				val camMulArr = val::array();
				for (int i = 0; i < 4; i++) {
					camMulArr.set(i, c.cam_mul[i]);
				}
				colorData.set("cam_mul", camMulArr);
			}
			{
				val preMulArr = val::array();
				for (int i = 0; i < 4; i++) {
					preMulArr.set(i, c.pre_mul[i]);
				}
				colorData.set("pre_mul", preMulArr);
			}

			// Color matrices, ICC profile and DNG color/levels are added below.
			colorData.set("flash_used",   c.flash_used);
			colorData.set("canon_ev",	 c.canon_ev);
			colorData.set("model2",	   std::string(c.model2));
			colorData.set("UniqueCameraModel", std::string(c.UniqueCameraModel));
			colorData.set("LocalizedCameraModel",
						std::string(c.LocalizedCameraModel));
			colorData.set("ImageUniqueID",	  std::string(c.ImageUniqueID));
			colorData.set("RawDataUniqueID",	std::string(c.RawDataUniqueID));
			colorData.set("raw_bps",	 (int)c.raw_bps);
			colorData.set("ExifColorSpace", c.ExifColorSpace);

			// Color-science matrices (camera <-> sRGB / XYZ).
			{
				val m = val::array();
				for (int i = 0; i < 3; i++) {
					val row = val::array();
					for (int j = 0; j < 4; j++) row.set(j, c.cmatrix[i][j]);
					m.set(i, row);
				}
				colorData.set("cmatrix", m);
			}
			{
				val m = val::array();
				for (int i = 0; i < 3; i++) {
					val row = val::array();
					for (int j = 0; j < 4; j++) row.set(j, c.rgb_cam[i][j]);
					m.set(i, row);
				}
				colorData.set("rgb_cam", m);
			}
			{
				val m = val::array();
				for (int i = 0; i < 4; i++) {
					val row = val::array();
					for (int j = 0; j < 3; j++) row.set(j, c.cam_xyz[i][j]);
					m.set(i, row);
				}
				colorData.set("cam_xyz", m);
			}

			// Embedded ICC profile (copied into a standalone Uint8Array).
			if (c.profile && c.profile_length > 0) {
				val u8 = val::global("Uint8Array").new_(c.profile_length);
				u8.call<void>("set", val(typed_memory_view(c.profile_length,
						reinterpret_cast<uint8_t *>(c.profile))));
				colorData.set("profile", u8);
			} else {
				colorData.set("profile", val::null());
			}
			colorData.set("profile_length", c.profile_length);

			// DNG color (per-illuminant) + levels (curated subset).
			{
				val dngColor = val::array();
				for (int k = 0; k < 2; k++) {
					const libraw_dng_color_t &dc = c.dng_color[k];
					val o = val::object();
					o.set("illuminant", dc.illuminant);
					val cm = val::array();
					for (int i = 0; i < 4; i++) {
						val row = val::array();
						for (int j = 0; j < 3; j++) row.set(j, dc.colormatrix[i][j]);
						cm.set(i, row);
					}
					o.set("colormatrix", cm);
					val fm = val::array();
					for (int i = 0; i < 3; i++) {
						val row = val::array();
						for (int j = 0; j < 4; j++) row.set(j, dc.forwardmatrix[i][j]);
						fm.set(i, row);
					}
					o.set("forwardmatrix", fm);
					val cal = val::array();
					for (int i = 0; i < 4; i++) {
						val row = val::array();
						for (int j = 0; j < 4; j++) row.set(j, dc.calibration[i][j]);
						cal.set(i, row);
					}
					o.set("calibration", cal);
					dngColor.set(k, o);
				}
				colorData.set("dng_color", dngColor);
			}
			{
				const libraw_dng_levels_t &dl = c.dng_levels;
				val o = val::object();
				val wl = val::array();
				for (int i = 0; i < 4; i++) wl.set(i, dl.dng_whitelevel[i]);
				o.set("dng_whitelevel", wl);
				val dcrop = val::array();
				for (int i = 0; i < 4; i++) dcrop.set(i, dl.default_crop[i]);
				o.set("default_crop", dcrop);
				val asn = val::array();
				for (int i = 0; i < 4; i++) asn.set(i, dl.asshotneutral[i]);
				o.set("asshotneutral", asn);
				val ab = val::array();
				for (int i = 0; i < 4; i++) ab.set(i, dl.analogbalance[i]);
				o.set("analogbalance", ab);
				o.set("baseline_exposure",   dl.baseline_exposure);
				o.set("LinearResponseLimit", dl.LinearResponseLimit);
				o.set("dng_black",           dl.dng_black);
				colorData.set("dng_levels", o);
			}

			meta.set("color_data", colorData);

			// --------------------------------------------------------------------
			// 2b) Lens info (imgdata.lens)
			// --------------------------------------------------------------------
			{
				const libraw_lensinfo_t &l = processor_->imgdata.lens;
				val lens = val::object();
				lens.set("Lens",                 std::string(l.Lens));
				lens.set("LensMake",             std::string(l.LensMake));
				lens.set("LensSerial",           std::string(l.LensSerial));
				lens.set("InternalLensSerial",   std::string(l.InternalLensSerial));
				lens.set("MinFocal",             l.MinFocal);
				lens.set("MaxFocal",             l.MaxFocal);
				lens.set("MaxAp4MinFocal",       l.MaxAp4MinFocal);
				lens.set("MaxAp4MaxFocal",       l.MaxAp4MaxFocal);
				lens.set("EXIF_MaxAp",           l.EXIF_MaxAp);
				lens.set("FocalLengthIn35mmFormat", (int)l.FocalLengthIn35mmFormat);

				const libraw_makernotes_lens_t &lm = l.makernotes;
				val mk = val::object();
				mk.set("Lens",        std::string(lm.Lens));
				mk.set("LensID",      (double)lm.LensID);
				mk.set("MinFocal",    lm.MinFocal);
				mk.set("MaxFocal",    lm.MaxFocal);
				mk.set("MaxAp",       lm.MaxAp);
				mk.set("MinAp",       lm.MinAp);
				mk.set("CurFocal",    lm.CurFocal);
				mk.set("CurAp",       lm.CurAp);
				mk.set("FocalLengthIn35mmFormat", lm.FocalLengthIn35mmFormat);
				mk.set("MinFocusDistance", lm.MinFocusDistance);
				mk.set("LensMount",   (int)lm.LensMount);
				mk.set("CameraMount", (int)lm.CameraMount);
				mk.set("body",        std::string(lm.body));
				lens.set("makernotes", mk);

				meta.set("lens", lens);
			}

			// --------------------------------------------------------------------
			// 2c) Shooting info / body serial (imgdata.shootinginfo)
			// --------------------------------------------------------------------
			{
				const libraw_shootinginfo_t &s = processor_->imgdata.shootinginfo;
				val si = val::object();
				si.set("DriveMode",          (int)s.DriveMode);
				si.set("FocusMode",          (int)s.FocusMode);
				si.set("MeteringMode",       (int)s.MeteringMode);
				si.set("AFPoint",            (int)s.AFPoint);
				si.set("ExposureMode",       (int)s.ExposureMode);
				si.set("ExposureProgram",    (int)s.ExposureProgram);
				si.set("ImageStabilization", (int)s.ImageStabilization);
				si.set("BodySerial",         std::string(s.BodySerial));
				si.set("InternalBodySerial", std::string(s.InternalBodySerial));
				meta.set("shootinginfo", si);
			}

			// --------------------------------------------------------------------
			// 2d) Extra identification params (imgdata.idata)
			// --------------------------------------------------------------------
			{
				const libraw_iparams_t &id = processor_->imgdata.idata;
				meta.set("software",         std::string(id.software));
				meta.set("normalized_make",  std::string(id.normalized_make));
				meta.set("normalized_model", std::string(id.normalized_model));
				meta.set("maker_index",      id.maker_index);
				meta.set("raw_count",        id.raw_count);
				meta.set("dng_version",      id.dng_version);
				meta.set("is_foveon",        id.is_foveon);
				meta.set("colors",           id.colors);
				meta.set("filters",          id.filters);
				meta.set("cdesc",            std::string(id.cdesc));
			}

			// --------------------------------------------------------------------
			// 2e) Extra size params (imgdata.sizes)
			// --------------------------------------------------------------------
			{
				const libraw_image_sizes_t &sz = processor_->imgdata.sizes;
				meta.set("iwidth",       sz.iwidth);
				meta.set("iheight",      sz.iheight);
				meta.set("raw_pitch",    sz.raw_pitch);
				meta.set("pixel_aspect", sz.pixel_aspect);
				meta.set("raw_aspect",   sz.raw_aspect);
				val crops = val::array();
				for (int k = 0; k < 2; k++) {
					val cr = val::object();
					cr.set("cleft",   sz.raw_inset_crops[k].cleft);
					cr.set("ctop",    sz.raw_inset_crops[k].ctop);
					cr.set("cwidth",  sz.raw_inset_crops[k].cwidth);
					cr.set("cheight", sz.raw_inset_crops[k].cheight);
					crops.set(k, cr);
				}
				meta.set("raw_inset_crops", crops);
			}

			// --------------------------------------------------------------------
			// 3) Common metadata (imgdata.metadata)
			// --------------------------------------------------------------------
			const libraw_metadata_common_t &mcom = processor_->imgdata.makernotes.common;
			val metaCommon = val::object();

			metaCommon.set("FlashEC",				mcom.FlashEC);
			metaCommon.set("FlashGN",				mcom.FlashGN);
			metaCommon.set("CameraTemperature",	  mcom.CameraTemperature);
			metaCommon.set("SensorTemperature",	  mcom.SensorTemperature);
			metaCommon.set("SensorTemperature2",	 mcom.SensorTemperature2);
			metaCommon.set("LensTemperature",		mcom.LensTemperature);
			metaCommon.set("AmbientTemperature",	 mcom.AmbientTemperature);
			metaCommon.set("BatteryTemperature",	 mcom.BatteryTemperature);
			metaCommon.set("exifAmbientTemperature", mcom.exifAmbientTemperature);
			metaCommon.set("exifHumidity",		   mcom.exifHumidity);
			metaCommon.set("exifPressure",		   mcom.exifPressure);
			metaCommon.set("exifWaterDepth",		 mcom.exifWaterDepth);
			metaCommon.set("exifAcceleration",	   mcom.exifAcceleration);
			metaCommon.set("exifCameraElevationAngle", mcom.exifCameraElevationAngle);
			metaCommon.set("real_ISO", mcom.real_ISO);
			metaCommon.set("exifExposureIndex", mcom.exifExposureIndex);
			metaCommon.set("ColorSpace", (int)mcom.ColorSpace);
			metaCommon.set("firmware",   std::string(mcom.firmware));
			metaCommon.set("ExposureCalibrationShift", mcom.ExposureCalibrationShift);

			// AF info data
			{
				val afArray = val::array();
				for (int i = 0; i < mcom.afcount; i++) {
					val afItem = val::object();
					const libraw_afinfo_item_t &afdata = mcom.afdata[i];
					afItem.set("AFInfoData_tag",	 afdata.AFInfoData_tag);
					afItem.set("AFInfoData_order",   afdata.AFInfoData_order);
					afItem.set("AFInfoData_version", afdata.AFInfoData_version);
					afItem.set("AFInfoData_length",  afdata.AFInfoData_length);
					// afdata.AFInfoData is a raw pointer
					// We skip showing contents unless you want to copy them.
					afArray.set(i, afItem);
				}
				metaCommon.set("afdata", afArray);
			}

			meta.set("metadata_common", metaCommon);

			// --------------------------------------------------------------------
			// 4) MakerNotes for the brand (conditional)
			//	We store them in a property named after the brand, e.g. `canon`,
			//	`nikon`, `sony`, etc.
			// --------------------------------------------------------------------
			std::string makeStr(processor_->imgdata.idata.make);
			std::string makeLower = makeStr;
			std::transform(makeLower.begin(), makeLower.end(), makeLower.begin(), [](unsigned char c){ return std::tolower(c); });

			// ================ CANON ================
			if (makeLower.find("canon") != std::string::npos)
			{
				val canonObj = val::object();
				const libraw_canon_makernotes_t &cCanon =
					processor_->imgdata.makernotes.canon;

				canonObj.set("ColorDataVer",		cCanon.ColorDataVer);
				canonObj.set("ColorDataSubVer",	 cCanon.ColorDataSubVer);
				canonObj.set("SpecularWhiteLevel",  cCanon.SpecularWhiteLevel);
				canonObj.set("NormalWhiteLevel",	cCanon.NormalWhiteLevel);

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, cCanon.ChannelBlackLevel[i]);
					}
					canonObj.set("ChannelBlackLevel", arr);
				}
				canonObj.set("AverageBlackLevel", cCanon.AverageBlackLevel);

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, cCanon.multishot[i]);
					}
					canonObj.set("multishot", arr);
				}

				canonObj.set("MeteringMode",		  cCanon.MeteringMode);
				canonObj.set("SpotMeteringMode",	  cCanon.SpotMeteringMode);
				canonObj.set("FlashMeteringMode",	 (int)cCanon.FlashMeteringMode);
				canonObj.set("FlashExposureLock",	 cCanon.FlashExposureLock);
				canonObj.set("ExposureMode",		  cCanon.ExposureMode);
				canonObj.set("AESetting",			 cCanon.AESetting);
				canonObj.set("ImageStabilization",	cCanon.ImageStabilization);
				canonObj.set("FlashMode",			 cCanon.FlashMode);
				canonObj.set("FlashActivity",		 cCanon.FlashActivity);
				canonObj.set("FlashBits",			 cCanon.FlashBits);
				canonObj.set("ManualFlashOutput",	 cCanon.ManualFlashOutput);
				canonObj.set("FlashOutput",		   cCanon.FlashOutput);
				canonObj.set("FlashGuideNumber",	  cCanon.FlashGuideNumber);
				canonObj.set("ContinuousDrive",	   cCanon.ContinuousDrive);
				canonObj.set("SensorWidth",		   cCanon.SensorWidth);
				canonObj.set("SensorHeight",		  cCanon.SensorHeight);
				canonObj.set("AFMicroAdjMode",		cCanon.AFMicroAdjMode);
				canonObj.set("AFMicroAdjValue",	   cCanon.AFMicroAdjValue);
				canonObj.set("MakernotesFlip",		cCanon.MakernotesFlip);
				canonObj.set("RecordMode",			cCanon.RecordMode);
				canonObj.set("SRAWQuality",		   cCanon.SRAWQuality);
				canonObj.set("wbi",				   (unsigned)cCanon.wbi);
				canonObj.set("RF_lensID",			 cCanon.RF_lensID);
				canonObj.set("AutoLightingOptimizer", cCanon.AutoLightingOptimizer);
				canonObj.set("HighlightTonePriority", cCanon.HighlightTonePriority);
				canonObj.set("Quality",			   cCanon.Quality);
				canonObj.set("CanonLog",			  cCanon.CanonLog);


				{
					val arr = val::array();
					for (int i = 0; i < 2; i++) {
						arr.set(i, cCanon.ISOgain[i]);
					}
					canonObj.set("ISOgain", arr);
				}

				meta.set("canon", canonObj);
			}
			// ================ NIKON ================
			else if (makeLower.find("nikon") != std::string::npos)
			{
				val nikonObj = val::object();
				const libraw_nikon_makernotes_t &cNikon =
					processor_->imgdata.makernotes.nikon;

				nikonObj.set("ExposureBracketValue", cNikon.ExposureBracketValue);
				nikonObj.set("ActiveDLighting",	  cNikon.ActiveDLighting);
				nikonObj.set("ShootingMode",		 (int)cNikon.ShootingMode);

				{
					val arr = val::array();
					for (int i = 0; i < 7; i++) {
						arr.set(i, cNikon.ImageStabilization[i]);
					}
					nikonObj.set("ImageStabilization", arr);
				}

				nikonObj.set("VibrationReduction",   (int)cNikon.VibrationReduction);
				nikonObj.set("FlashSetting",		 std::string(cNikon.FlashSetting));
				nikonObj.set("FlashType",		   std::string(cNikon.FlashType));

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, cNikon.FlashExposureCompensation[i]);
					}
					nikonObj.set("FlashExposureCompensation", arr);
				}

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, cNikon.ExternalFlashExposureComp[i]);
					}
					nikonObj.set("ExternalFlashExposureComp", arr);
				}

				nikonObj.set("FlashExposureBracketValue0",
							cNikon.FlashExposureBracketValue[0]);
				nikonObj.set("FlashExposureBracketValue1",
							cNikon.FlashExposureBracketValue[1]);
				nikonObj.set("FlashExposureBracketValue2",
							cNikon.FlashExposureBracketValue[2]);
				nikonObj.set("FlashExposureBracketValue3",
							cNikon.FlashExposureBracketValue[3]);

				nikonObj.set("FlashMode",				(int)cNikon.FlashMode);
				nikonObj.set("FlashExposureCompensation2",
													(int)cNikon.FlashExposureCompensation2);
				nikonObj.set("FlashExposureCompensation3",
													(int)cNikon.FlashExposureCompensation3);
				nikonObj.set("FlashExposureCompensation4",
													(int)cNikon.FlashExposureCompensation4);
				nikonObj.set("FlashSource",			 (int)cNikon.FlashSource);
				nikonObj.set("FlashFirmware0",		  (int)cNikon.FlashFirmware[0]);
				nikonObj.set("FlashFirmware1",		  (int)cNikon.FlashFirmware[1]);
				nikonObj.set("ExternalFlashFlags",	  (int)cNikon.ExternalFlashFlags);
				nikonObj.set("FlashControlCommanderMode",(int)cNikon.FlashControlCommanderMode);
				nikonObj.set("FlashOutputAndCompensation",(int)cNikon.FlashOutputAndCompensation);
				nikonObj.set("FlashFocalLength",		(int)cNikon.FlashFocalLength);
				nikonObj.set("FlashGNDistance",		 (int)cNikon.FlashGNDistance);

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, (int)cNikon.FlashGroupOutputAndCompensation[i]);
					}
					nikonObj.set("FlashGroupOutputAndCompensation", arr);
				}

				nikonObj.set("FlashGroupControlMode0", (int)cNikon.FlashGroupControlMode[0]);
				nikonObj.set("FlashGroupControlMode1", (int)cNikon.FlashGroupControlMode[1]);
				nikonObj.set("FlashGroupControlMode2", (int)cNikon.FlashGroupControlMode[2]);
				nikonObj.set("FlashGroupControlMode3", (int)cNikon.FlashGroupControlMode[3]);

				nikonObj.set("FlashColorFilter",	 (int)cNikon.FlashColorFilter);
				nikonObj.set("NEFCompression",	   (int)cNikon.NEFCompression);
				nikonObj.set("ExposureMode",		 cNikon.ExposureMode);
				nikonObj.set("ExposureProgram",	  cNikon.ExposureProgram);
				nikonObj.set("nMEshots",			 cNikon.nMEshots);
				nikonObj.set("MEgainOn",			 (int)cNikon.MEgainOn);

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, cNikon.ME_WB[i]);
					}
					nikonObj.set("ME_WB", arr);
				}

				nikonObj.set("AFFineTune",	   (int)cNikon.AFFineTune);
				nikonObj.set("AFFineTuneIndex",  (int)cNikon.AFFineTuneIndex);
				nikonObj.set("AFFineTuneAdj",	(int)cNikon.AFFineTuneAdj);
				nikonObj.set("LensDataVersion",  cNikon.LensDataVersion);
				nikonObj.set("FlashInfoVersion", cNikon.FlashInfoVersion);
				nikonObj.set("ColorBalanceVersion", cNikon.ColorBalanceVersion);
				nikonObj.set("key", (int)cNikon.key);

				{
					val arr = val::array();
					for (int i = 0; i < 4; i++) {
						arr.set(i, cNikon.NEFBitDepth[i]);
					}
					nikonObj.set("NEFBitDepth", arr);
				}

				nikonObj.set("HighSpeedCropFormat",  (int)cNikon.HighSpeedCropFormat);
				val hsc = val::object();
				hsc.set("cleft",   cNikon.SensorHighSpeedCrop.cleft);
				hsc.set("ctop",	cNikon.SensorHighSpeedCrop.ctop);
				hsc.set("cwidth",  cNikon.SensorHighSpeedCrop.cwidth);
				hsc.set("cheight", cNikon.SensorHighSpeedCrop.cheight);
				nikonObj.set("SensorHighSpeedCrop", hsc);

				nikonObj.set("SensorWidth",  (int)cNikon.SensorWidth);
				nikonObj.set("SensorHeight", (int)cNikon.SensorHeight);
				nikonObj.set("Active_D_Lighting", (int)cNikon.Active_D_Lighting);
				nikonObj.set("ShotInfoVersion",   cNikon.ShotInfoVersion);
				nikonObj.set("MakernotesFlip",	cNikon.MakernotesFlip);
				nikonObj.set("RollAngle",		 cNikon.RollAngle);
				nikonObj.set("PitchAngle",		cNikon.PitchAngle);
				nikonObj.set("YawAngle",		  cNikon.YawAngle);

				meta.set("nikon", nikonObj);
			}
			// ================ FUJI ================
			else if (makeLower.find("fuji") != std::string::npos ||
					makeLower.find("fujifilm") != std::string::npos)
			{
				val fujiObj = val::object();
				const libraw_fuji_info_t &cFuji =
					processor_->imgdata.makernotes.fuji;

				fujiObj.set("ExpoMidPointShift",		cFuji.ExpoMidPointShift);
				fujiObj.set("DynamicRange",			 cFuji.DynamicRange);
				fujiObj.set("FilmMode",				 cFuji.FilmMode);
				fujiObj.set("DynamicRangeSetting",	  cFuji.DynamicRangeSetting);
				fujiObj.set("DevelopmentDynamicRange",  cFuji.DevelopmentDynamicRange);
				fujiObj.set("AutoDynamicRange",		 cFuji.AutoDynamicRange);
				fujiObj.set("DRangePriority",		   cFuji.DRangePriority);
				fujiObj.set("DRangePriorityAuto",	   cFuji.DRangePriorityAuto);
				fujiObj.set("DRangePriorityFixed",	  cFuji.DRangePriorityFixed);
				fujiObj.set("BrightnessCompensation",   cFuji.BrightnessCompensation);
				fujiObj.set("FocusMode",				cFuji.FocusMode);
				fujiObj.set("AFMode",				   cFuji.AFMode);

				{
					val arr = val::array();
					arr.set(0, cFuji.FocusPixel[0]);
					arr.set(1, cFuji.FocusPixel[1]);
					fujiObj.set("FocusPixel", arr);
				}

				fujiObj.set("PrioritySettings",		 cFuji.PrioritySettings);
				fujiObj.set("FocusSettings",			cFuji.FocusSettings);
				fujiObj.set("AF_C_Settings",			cFuji.AF_C_Settings);
				fujiObj.set("FocusWarning",			 cFuji.FocusWarning);

				{
					val arr = val::array();
					arr.set(0, cFuji.ImageStabilization[0]);
					arr.set(1, cFuji.ImageStabilization[1]);
					arr.set(2, cFuji.ImageStabilization[2]);
					fujiObj.set("ImageStabilization", arr);
				}

				fujiObj.set("FlashMode",		cFuji.FlashMode);
				fujiObj.set("WB_Preset",		cFuji.WB_Preset);
				fujiObj.set("ShutterType",	  cFuji.ShutterType);
				fujiObj.set("ExrMode",		  cFuji.ExrMode);
				fujiObj.set("Macro",		   (int)cFuji.Macro);
				fujiObj.set("Rating",		 (int)cFuji.Rating);
				fujiObj.set("CropMode",	   (int)cFuji.CropMode);

				fujiObj.set("SerialSignature", std::string(cFuji.SerialSignature));
				fujiObj.set("SensorID",		std::string(cFuji.SensorID));
				fujiObj.set("RAFVersion",	  std::string(cFuji.RAFVersion));
				fujiObj.set("RAFDataGeneration", cFuji.RAFDataGeneration);
				fujiObj.set("RAFDataVersion",	cFuji.RAFDataVersion);
				fujiObj.set("isTSNERDTS",		cFuji.isTSNERDTS);
				fujiObj.set("DriveMode",		 (int)cFuji.DriveMode);

				{
					val arr = val::array();
					for (int i = 0; i < 9; i++) {
						arr.set(i, cFuji.BlackLevel[i]);
					}
					fujiObj.set("BlackLevel", arr);
				}

				{
					val arr = val::array();
					for (int i = 0; i < 32; i++) {
						arr.set(i, cFuji.RAFData_ImageSizeTable[i]);
					}
					fujiObj.set("RAFData_ImageSizeTable", arr);
				}
				fujiObj.set("AutoBracketing",	cFuji.AutoBracketing);
				fujiObj.set("SequenceNumber",	cFuji.SequenceNumber);
				fujiObj.set("SeriesLength",	  cFuji.SeriesLength);

				{
					val arr = val::array();
					arr.set(0, cFuji.PixelShiftOffset[0]);
					arr.set(1, cFuji.PixelShiftOffset[1]);
					fujiObj.set("PixelShiftOffset", arr);
				}

				fujiObj.set("ImageCount", cFuji.ImageCount);

				meta.set("fuji", fujiObj);
			}
			// ================ SONY ================
			else if (makeLower.find("sony") != std::string::npos)
			{
				val sonyObj = val::object();
				const libraw_sony_info_t &cSony =
					processor_->imgdata.makernotes.sony;

				sonyObj.set("CameraType",		 (int)cSony.CameraType);
				sonyObj.set("Sony0x9400_version", (int)cSony.Sony0x9400_version);
				sonyObj.set("Sony0x9400_ReleaseMode2",
							(int)cSony.Sony0x9400_ReleaseMode2);
				sonyObj.set("Sony0x9400_SequenceImageNumber",
							cSony.Sony0x9400_SequenceImageNumber);
				sonyObj.set("Sony0x9400_SequenceLength1",
							(int)cSony.Sony0x9400_SequenceLength1);
				sonyObj.set("Sony0x9400_SequenceFileNumber",
							cSony.Sony0x9400_SequenceFileNumber);
				sonyObj.set("Sony0x9400_SequenceLength2",
							(int)cSony.Sony0x9400_SequenceLength2);
				sonyObj.set("AFAreaModeSetting",	 (int)cSony.AFAreaModeSetting);
				sonyObj.set("AFAreaMode",			(int)cSony.AFAreaMode);
				{
					val arr = val::array();
					arr.set(0, cSony.FlexibleSpotPosition[0]);
					arr.set(1, cSony.FlexibleSpotPosition[1]);
					sonyObj.set("FlexibleSpotPosition", arr);
				}
				sonyObj.set("AFPointSelected",	  (int)cSony.AFPointSelected);
				sonyObj.set("AFPointSelected_0x201e",(int)cSony.AFPointSelected_0x201e);
				sonyObj.set("AFType",			   (int)cSony.AFType);

				{
					val arr = val::array();
					arr.set(0, cSony.FocusLocation[0]);
					arr.set(1, cSony.FocusLocation[1]);
					arr.set(2, cSony.FocusLocation[2]);
					arr.set(3, cSony.FocusLocation[3]);
					sonyObj.set("FocusLocation", arr);
				}

				sonyObj.set("FocusPosition",	  (int)cSony.FocusPosition);
				sonyObj.set("AFMicroAdjValue",	(int)cSony.AFMicroAdjValue);
				sonyObj.set("AFMicroAdjOn",	   (int)cSony.AFMicroAdjOn);
				sonyObj.set("AFMicroAdjRegisteredLenses",
							(int)cSony.AFMicroAdjRegisteredLenses);
				sonyObj.set("VariableLowPassFilter",
							(int)cSony.VariableLowPassFilter);
				sonyObj.set("LongExposureNoiseReduction",
							cSony.LongExposureNoiseReduction);
				sonyObj.set("HighISONoiseReduction",
							(int)cSony.HighISONoiseReduction);

				{
					val arr = val::array();
					arr.set(0, cSony.HDR[0]);
					arr.set(1, cSony.HDR[1]);
					sonyObj.set("HDR", arr);
				}

				sonyObj.set("group2010",		(int)cSony.group2010);
				sonyObj.set("group9050",		(int)cSony.group9050);
				sonyObj.set("real_iso_offset",  (int)cSony.real_iso_offset);
				sonyObj.set("MeteringMode_offset",(int)cSony.MeteringMode_offset);
				sonyObj.set("ExposureProgram_offset",(int)cSony.ExposureProgram_offset);
				sonyObj.set("ReleaseMode2_offset",(int)cSony.ReleaseMode2_offset);
				sonyObj.set("MinoltaCamID",	  cSony.MinoltaCamID);
				sonyObj.set("firmware",		  cSony.firmware);
				sonyObj.set("ImageCount3_offset",(int)cSony.ImageCount3_offset);
				sonyObj.set("ImageCount3",	   cSony.ImageCount3);
				sonyObj.set("ElectronicFrontCurtainShutter",
							cSony.ElectronicFrontCurtainShutter);
				sonyObj.set("MeteringMode2",	 (int)cSony.MeteringMode2);
				sonyObj.set("SonyDateTime",	  std::string(cSony.SonyDateTime));
				sonyObj.set("ShotNumberSincePowerUp",
							cSony.ShotNumberSincePowerUp);
				sonyObj.set("PixelShiftGroupPrefix",   cSony.PixelShiftGroupPrefix);
				sonyObj.set("PixelShiftGroupID",	   cSony.PixelShiftGroupID);
				sonyObj.set("nShotsInPixelShiftGroup", (int)cSony.nShotsInPixelShiftGroup);
				sonyObj.set("numInPixelShiftGroup",	(int)cSony.numInPixelShiftGroup);
				sonyObj.set("prd_ImageHeight",		 cSony.prd_ImageHeight);
				sonyObj.set("prd_ImageWidth",		  cSony.prd_ImageWidth);
				sonyObj.set("prd_Total_bps",		   cSony.prd_Total_bps);
				sonyObj.set("prd_Active_bps",		  cSony.prd_Active_bps);
				sonyObj.set("prd_StorageMethod",	   cSony.prd_StorageMethod);
				sonyObj.set("prd_BayerPattern",		cSony.prd_BayerPattern);
				sonyObj.set("SonyRawFileType",		 (int)cSony.SonyRawFileType);
				sonyObj.set("RAWFileType",			 (int)cSony.RAWFileType);
				sonyObj.set("RawSizeType",			 (int)cSony.RawSizeType);
				sonyObj.set("Quality",				 cSony.Quality);
				sonyObj.set("FileFormat",			  cSony.FileFormat);
				sonyObj.set("MetaVersion",			 std::string(cSony.MetaVersion));

				meta.set("sony", sonyObj);
			}
			// ================ PANASONIC ================
			else if (makeLower.find("panasonic") != std::string::npos)
			{
				val panObj = val::object();
				const libraw_panasonic_makernotes_t &cPan =
					processor_->imgdata.makernotes.panasonic;

				panObj.set("Compression",	   (int)cPan.Compression);
				panObj.set("BlackLevelDim",	 (int)cPan.BlackLevelDim);

				{
					val arr = val::array();
					for (int i = 0; i < 8; i++) {
						arr.set(i, cPan.BlackLevel[i]);
					}
					panObj.set("BlackLevel", arr);
				}

				panObj.set("Multishot",	  cPan.Multishot);
				panObj.set("gamma",		  cPan.gamma);

				{
					val arr = val::array();
					arr.set(0, cPan.HighISOMultiplier[0]);
					arr.set(1, cPan.HighISOMultiplier[1]);
					arr.set(2, cPan.HighISOMultiplier[2]);
					panObj.set("HighISOMultiplier", arr);
				}

				panObj.set("FocusStepNear",	 cPan.FocusStepNear);
				panObj.set("FocusStepCount",	cPan.FocusStepCount);
				panObj.set("ZoomPosition",	  cPan.ZoomPosition);
				panObj.set("LensManufacturer",  cPan.LensManufacturer);

				meta.set("panasonic", panObj);
			}
			// ================ OLYMPUS ================
			else if (makeLower.find("olympus") != std::string::npos)
			{
				val olyObj = val::object();
				const libraw_olympus_makernotes_t &cOly =
					processor_->imgdata.makernotes.olympus;

				{
					val arr = val::array();
					arr.set(0, cOly.CameraType2[0]);
					arr.set(1, cOly.CameraType2[1]);
					arr.set(2, cOly.CameraType2[2]);
					arr.set(3, cOly.CameraType2[3]);
					arr.set(4, cOly.CameraType2[4]);
					arr.set(5, cOly.CameraType2[5]);
					olyObj.set("CameraType2", arr);
				}
				olyObj.set("ValidBits",		(int)cOly.ValidBits);

				{
					val arr = val::array();
					arr.set(0, cOly.DriveMode[0]);
					arr.set(1, cOly.DriveMode[1]);
					arr.set(2, cOly.DriveMode[2]);
					arr.set(3, cOly.DriveMode[3]);
					arr.set(4, cOly.DriveMode[4]);
					olyObj.set("DriveMode", arr);
				}

				olyObj.set("ColorSpace",  (int)cOly.ColorSpace);
				{
					val arr = val::array();
					arr.set(0, cOly.FocusMode[0]);
					arr.set(1, cOly.FocusMode[1]);
					olyObj.set("FocusMode", arr);
				}
				olyObj.set("AutoFocus",		(int)cOly.AutoFocus);
				olyObj.set("AFPoint",		 (int)cOly.AFPoint);
				{
					val arr = val::array();
					for (int i = 0; i < 64; i++) {
						arr.set(i, cOly.AFAreas[i]);
					}
					olyObj.set("AFAreas", arr);
				}
				{
					val arr = val::array();
					arr.set(0, cOly.AFPointSelected[0]);
					arr.set(1, cOly.AFPointSelected[1]);
					olyObj.set("AFPointSelected", arr);
				}

				olyObj.set("AFResult", (int)cOly.AFResult);
				olyObj.set("AFFineTune", (int)cOly.AFFineTune);

				{
					val arr = val::array();
					arr.set(0, (int)cOly.AFFineTuneAdj[0]);
					arr.set(1, (int)cOly.AFFineTuneAdj[1]);
					arr.set(2, (int)cOly.AFFineTuneAdj[2]);
					olyObj.set("AFFineTuneAdj", arr);
				}

				// Many more fields exist in the struct if you want them all.
				olyObj.set("AspectFrameLeft",  (int)cOly.AspectFrame[0]);
				olyObj.set("AspectFrameTop",   (int)cOly.AspectFrame[1]);
				olyObj.set("AspectFrameWidth", (int)cOly.AspectFrame[2]);
				olyObj.set("AspectFrameHeight",(int)cOly.AspectFrame[3]);
				olyObj.set("Panorama_mode",	cOly.Panorama_mode);
				olyObj.set("Panorama_frameNum",cOly.Panorama_frameNum);

				meta.set("olympus", olyObj);
			}
			// ================ PENTAX ================
			else if (makeLower.find("pentax") != std::string::npos)
			{
				val pentaxObj = val::object();
				const libraw_pentax_makernotes_t &cPent =
					processor_->imgdata.makernotes.pentax;

				{
					val arr = val::array();
					arr.set(0, cPent.DriveMode[0]);
					arr.set(1, cPent.DriveMode[1]);
					arr.set(2, cPent.DriveMode[2]);
					arr.set(3, cPent.DriveMode[3]);
					pentaxObj.set("DriveMode", arr);
				}
				{
					val arr = val::array();
					arr.set(0, cPent.FocusMode[0]);
					arr.set(1, cPent.FocusMode[1]);
					pentaxObj.set("FocusMode", arr);
				}
				{
					val arr = val::array();
					arr.set(0, cPent.AFPointSelected[0]);
					arr.set(1, cPent.AFPointSelected[1]);
					pentaxObj.set("AFPointSelected", arr);
				}
				pentaxObj.set("AFPointSelected_Area", (int)cPent.AFPointSelected_Area);
				pentaxObj.set("AFPointsInFocus_version", cPent.AFPointsInFocus_version);
				pentaxObj.set("AFPointsInFocus",	   (unsigned)cPent.AFPointsInFocus);
				pentaxObj.set("FocusPosition",		 cPent.FocusPosition);
				pentaxObj.set("AFAdjustment",		  cPent.AFAdjustment);
				pentaxObj.set("AFPointMode",		   (int)cPent.AFPointMode);
				pentaxObj.set("MultiExposure",		 (int)cPent.MultiExposure);
				pentaxObj.set("Quality",			   cPent.Quality);

				meta.set("pentax", pentaxObj);
			}
			// ================ HASSELBLAD ================
			else if (makeLower.find("hasselblad") != std::string::npos)
			{
				val hassObj = val::object();
				const libraw_hasselblad_makernotes_t &cHass =
					processor_->imgdata.makernotes.hasselblad;

				hassObj.set("BaseISO",		  cHass.BaseISO);
				hassObj.set("Gain",			cHass.Gain);
				hassObj.set("Sensor",		  std::string(cHass.Sensor));
				hassObj.set("SensorUnit",	  std::string(cHass.SensorUnit));
				hassObj.set("HostBody",		std::string(cHass.HostBody));
				hassObj.set("SensorCode",	  cHass.SensorCode);
				hassObj.set("SensorSubCode",   cHass.SensorSubCode);
				hassObj.set("CoatingCode",	 cHass.CoatingCode);
				hassObj.set("uncropped",	   cHass.uncropped);
				hassObj.set("CaptureSequenceInitiator",
							std::string(cHass.CaptureSequenceInitiator));
				hassObj.set("SensorUnitConnector",
							std::string(cHass.SensorUnitConnector));
				hassObj.set("format",		  cHass.format);
				{
					val arr = val::array();
					arr.set(0, cHass.nIFD_CM[0]);
					arr.set(1, cHass.nIFD_CM[1]);
					hassObj.set("nIFD_CM", arr);
				}
				{
					val arr = val::array();
					arr.set(0, cHass.RecommendedCrop[0]);
					arr.set(1, cHass.RecommendedCrop[1]);
					hassObj.set("RecommendedCrop", arr);
				}
				{
					// 4x3 matrix
					val outer = val::array();
					for (int i = 0; i < 4; i++) {
						val row = val::array();
						for (int j = 0; j < 3; j++) {
							row.set(j, cHass.mnColorMatrix[i][j]);
						}
						outer.set(i, row);
					}
					hassObj.set("mnColorMatrix", outer);
				}

				meta.set("hasselblad", hassObj);
			}
			// ================ RICOH ================
			else if (makeLower.find("ricoh") != std::string::npos)
			{
				val ricohObj = val::object();
				const libraw_ricoh_makernotes_t &cRicoh =
					processor_->imgdata.makernotes.ricoh;

				ricohObj.set("AFStatus",		 cRicoh.AFStatus);

				{
					val arrX = val::array();
					arrX.set(0, cRicoh.AFAreaXPosition[0]);
					arrX.set(1, cRicoh.AFAreaXPosition[1]);
					ricohObj.set("AFAreaXPosition", arrX);
				}
				{
					val arrY = val::array();
					arrY.set(0, cRicoh.AFAreaYPosition[0]);
					arrY.set(1, cRicoh.AFAreaYPosition[1]);
					ricohObj.set("AFAreaYPosition", arrY);
				}
				ricohObj.set("AFAreaMode",		 (int)cRicoh.AFAreaMode);
				ricohObj.set("SensorWidth",		cRicoh.SensorWidth);
				ricohObj.set("SensorHeight",	   cRicoh.SensorHeight);
				ricohObj.set("CroppedImageWidth",  cRicoh.CroppedImageWidth);
				ricohObj.set("CroppedImageHeight", cRicoh.CroppedImageHeight);
				ricohObj.set("WideAdapter",		cRicoh.WideAdapter);
				ricohObj.set("CropMode",		   cRicoh.CropMode);
				ricohObj.set("NDFilter",		   cRicoh.NDFilter);
				ricohObj.set("AutoBracketing",	 cRicoh.AutoBracketing);
				ricohObj.set("MacroMode",		  cRicoh.MacroMode);
				ricohObj.set("FlashMode",		  cRicoh.FlashMode);
				ricohObj.set("FlashExposureComp",  cRicoh.FlashExposureComp);
				ricohObj.set("ManualFlashOutput",  cRicoh.ManualFlashOutput);

				meta.set("ricoh", ricohObj);
			}
			// ================ SAMSUNG ================
			else if (makeLower.find("samsung") != std::string::npos)
			{
				val samsungObj = val::object();
				const libraw_samsung_makernotes_t &cSamsung =
					processor_->imgdata.makernotes.samsung;

				{
					val arr = val::array();
					arr.set(0, cSamsung.ImageSizeFull[0]);
					arr.set(1, cSamsung.ImageSizeFull[1]);
					arr.set(2, cSamsung.ImageSizeFull[2]);
					arr.set(3, cSamsung.ImageSizeFull[3]);
					samsungObj.set("ImageSizeFull", arr);
				}
				{
					val arr = val::array();
					arr.set(0, cSamsung.ImageSizeCrop[0]);
					arr.set(1, cSamsung.ImageSizeCrop[1]);
					arr.set(2, cSamsung.ImageSizeCrop[2]);
					arr.set(3, cSamsung.ImageSizeCrop[3]);
					samsungObj.set("ImageSizeCrop", arr);
				}

				{
					val arr = val::array();
					for (int i = 0; i < 11; i++) {
						arr.set(i, cSamsung.key[i]);
					}
					samsungObj.set("key", arr);
				}

				samsungObj.set("ColorSpace0", cSamsung.ColorSpace[0]);
				samsungObj.set("ColorSpace1", cSamsung.ColorSpace[1]);

				samsungObj.set("DigitalGain", cSamsung.DigitalGain);
				samsungObj.set("DeviceType",  cSamsung.DeviceType);
				samsungObj.set("LensFirmware", std::string(cSamsung.LensFirmware));

				meta.set("samsung", samsungObj);
			}
			// ================ KODAK ================
			else if (makeLower.find("kodak") != std::string::npos)
			{
				val kodakObj = val::object();
				const libraw_kodak_makernotes_t &cKodak =
					processor_->imgdata.makernotes.kodak;

				kodakObj.set("BlackLevelTop",	  cKodak.BlackLevelTop);
				kodakObj.set("BlackLevelBottom",   cKodak.BlackLevelBottom);
				kodakObj.set("offset_left",		cKodak.offset_left);
				kodakObj.set("offset_top",		 cKodak.offset_top);
				kodakObj.set("clipBlack",		  cKodak.clipBlack);
				kodakObj.set("clipWhite",		  cKodak.clipWhite);

				kodakObj.set("val018percent", cKodak.val018percent);
				kodakObj.set("val100percent", cKodak.val100percent);
				kodakObj.set("val170percent", cKodak.val170percent);
				kodakObj.set("MakerNoteKodak8a", cKodak.MakerNoteKodak8a);
				kodakObj.set("ISOCalibrationGain", cKodak.ISOCalibrationGain);
				kodakObj.set("AnalogISO", cKodak.AnalogISO);

				meta.set("kodak", kodakObj);
			}
			// ================ PHASE ONE (p1) ================
			else if (makeLower.find("phase one") != std::string::npos)
			{
				val p1Obj = val::object();
				const libraw_p1_makernotes_t &cP1 = processor_->imgdata.makernotes.phaseone;

				p1Obj.set("Software",	   std::string(cP1.Software));
				p1Obj.set("SystemType",	 std::string(cP1.SystemType));
				p1Obj.set("FirmwareString", std::string(cP1.FirmwareString));
				p1Obj.set("SystemModel",	std::string(cP1.SystemModel));

				meta.set("p1", p1Obj);
			}
		}
		return meta;
	}

	val imageData() {
		if (!processor_) {
			return val::undefined();
		}
		ensureUnpacked();
		if (!isProcessed) processImage();
		return makeProcessedImage();
	}

	val render(val settings) {
		if (!processor_) return val::undefined();
		ensureUnpacked();
		applySettings(settings);
		processImage();
		return makeProcessedImage();
	}

	val renderPreview(val settings, unsigned maxDimension) {
		if (!processor_) return val::undefined();
		ensureUnpacked();
		applySettings(settings);
		processImage();
		return makeProcessedPreview(std::max(1u, maxDimension));
	}

    val thumbnailData() {
		if (!processor_) return val::undefined();

        // Call LibRaw's unpack_thumb function
        int ret = processor_->unpack_thumb();

        if (ret != LIBRAW_SUCCESS) return val::undefined();

        // Get thumbnail data structure
        libraw_processed_image_t *img = processor_->dcraw_make_mem_thumb();

        if (!img) return val::undefined();

        val resultObj = val::object();

        resultObj.set("data", toJSTypedArray(8, img->data_size, img->data));

        // dcraw_make_mem_thumb() only fills width/height for bitmap thumbnails;
        // for JPEG-passthrough it leaves them at 0, so fall back to the dimensions
        // LibRaw parsed into the thumbnail struct during identify.
        int thumbWidth  = img->width  ? img->width  : processor_->imgdata.thumbnail.twidth;
        int thumbHeight = img->height ? img->height : processor_->imgdata.thumbnail.theight;
        resultObj.set("width", thumbWidth);
        resultObj.set("height", thumbHeight);

        std::string formatStr = "unknown";
        if (img->type == LIBRAW_IMAGE_JPEG) formatStr = "jpeg";
        else if (img->type == LIBRAW_IMAGE_BITMAP) formatStr = "bitmap";

        resultObj.set("format", formatStr);

        LibRaw::dcraw_clear_mem(img);

        return resultObj;
    }

	// Returns the raw, undebayered sensor data (16-bit mosaic) without demosaicing.
	val rawImageData() {
		if (!processor_) {
			return val::undefined();
		}

		// Unpack (but not dcraw_process) so we keep the raw mosaic.
		const double unpackStart = emscripten_get_now();
		ensureUnpacked();
		const double unpackMs = emscripten_get_now() - unpackStart;

		auto &raw = processor_->imgdata.rawdata;
		auto &sizes = processor_->imgdata.sizes;

		// Only single-channel ushort raw_image is supported here
		if (!raw.raw_image) {
			return val::undefined();
		}

		val resultObj = val::object();
		resultObj.set("raw_height",  sizes.raw_height);
		resultObj.set("raw_width",   sizes.raw_width);
		resultObj.set("top_margin",  sizes.top_margin);
		resultObj.set("left_margin", sizes.left_margin);
		resultObj.set("height",      sizes.height);
		resultObj.set("width",       sizes.width);
		const size_t packedRowBytes =
			static_cast<size_t>(sizes.raw_width) * sizeof(uint16_t);
		const size_t sourceRowBytes = sizes.raw_pitch >= packedRowBytes
			? static_cast<size_t>(sizes.raw_pitch)
			: packedRowBytes;
		resultObj.set("raw_pitch", static_cast<unsigned>(sourceRowBytes));

		const size_t pixelCount =
			static_cast<size_t>(sizes.raw_height) * static_cast<size_t>(sizes.raw_width);
		const double copyStart = emscripten_get_now();
		val typedArray = val::undefined();
		if (sourceRowBytes == packedRowBytes) {
			// Normal Bayer planes are contiguous. Copy once across the WASM/JS
			// boundary; the owned JS buffer remains safe after recycle/dispose.
			typedArray = toJSTypedArray(16, pixelCount * sizeof(uint16_t),
				reinterpret_cast<uint8_t*>(raw.raw_image));
		} else {
			typedArray = val::global("Uint16Array").new_(val(static_cast<unsigned>(pixelCount)));
			for (unsigned row = 0; row < sizes.raw_height; ++row) {
				auto *source = reinterpret_cast<uint16_t*>(
					reinterpret_cast<uint8_t*>(raw.raw_image) +
					static_cast<size_t>(row) * sourceRowBytes
				);
				val rowView = val(typed_memory_view(sizes.raw_width, source));
				typedArray.call<void>(
					"set",
					rowView,
					val(static_cast<unsigned>(static_cast<size_t>(row) * sizes.raw_width))
				);
			}
		}
		resultObj.set("data", typedArray);
		val timings = val::object();
		libraw_decoder_info_t decoderInfo;
		processor_->get_decoder_info(&decoderInfo);
		timings.set("decoder", std::string(decoderInfo.decoder_name));
		timings.set("inputCopyMs", inputCopyMs);
		timings.set("identifyMs", identifyMs);
		timings.set("unpackMs", unpackMs);
		timings.set("sensorCopyMs", emscripten_get_now() - copyStart);
		resultObj.set("timings", timings);

		return resultObj;
	}

	// Returns a compact, display-oriented overview of the raw sensor plane.
	//
	// Each output pixel contains four Uint16 values: averaged red, green, blue,
	// and monochrome samples. The full mosaic remains owned by this worker, so a
	// later rawImageData() call only needs to copy the already-unpacked plane.
	val rawImagePreview(unsigned maxDimension) {
		return mosaicPreview(maxDimension, false, nullptr);
	}

	// The mosaic at half the sensor's width and height. The size comes from the
	// opened file, so callers can queue this request together with open().
	// `limit` bounds the longer side when it is not zero.
	val rawImageHalfPreview(unsigned limit, bool shared) {
		if (!processor_) return val::undefined();
		const auto &sizes = processor_->imgdata.sizes;
		const unsigned longest = std::max(sizes.raw_width, sizes.raw_height);
		const unsigned half = longest ? (longest + 1) / 2 : 2048;
		const unsigned maxDimension = limit ? std::min(limit, half) : half;
		val preview = mosaicPreview(maxDimension, shared, nullptr);
		// The size to give rawImagePreview() for the same mosaic.
		if (!preview.isUndefined()) preview.set("max_dimension", maxDimension);
		return preview;
	}

	// The same mosaic as rawImagePreview(), after the caller's shadow-color plan.
	val rawImageBalancedPreview(unsigned maxDimension, const val &settings) {
		if (!processor_) return val::undefined();
		MosaicChromaPlan plan;
		plan.left = settings["left"].as<int>();
		plan.top = settings["top"].as<int>();
		plan.right = plan.left + settings["width"].as<int>();
		plan.bottom = plan.top + settings["height"].as<int>();
		plan.black = settings["black"].as<int>();
		plan.white = settings["white"].as<int>();
		plan.xtrans = settings["xtrans"].as<bool>();
		plan.noise = settings["noise"].as<double>();
		plan.redGain = settings["redGain"].as<double>();
		plan.blueGain = settings["blueGain"].as<double>();
		plan.offsets[0] = settings["redOffset"].as<int>();
		plan.offsets[1] = settings["greenOffset"].as<int>();
		plan.offsets[2] = settings["blueOffset"].as<int>();
		plan.radius = plan.noise > 0 ? 2 : plan.xtrans ? 1 : 0;
		return mosaicPreview(maxDimension, false, &plan);
	}

private:
	val mosaicPreview(unsigned maxDimension, bool shared, const MosaicChromaPlan *plan) {
		if (!processor_) {
			return val::undefined();
		}

		const double unpackStart = emscripten_get_now();
		ensureUnpacked();
		const double unpackMs = emscripten_get_now() - unpackStart;
		const double preparationStart = emscripten_get_now();

		auto &raw = processor_->imgdata.rawdata;
		auto &sizes = processor_->imgdata.sizes;
		if (!raw.raw_image || !sizes.raw_width || !sizes.raw_height) {
			return val::undefined();
		}
		const size_t packedRowBytes =
			static_cast<size_t>(sizes.raw_width) * sizeof(uint16_t);
		const size_t sourceRowBytes = sizes.raw_pitch >= packedRowBytes
			? static_cast<size_t>(sizes.raw_pitch)
			: packedRowBytes;

		const unsigned safeMaxDimension = std::max(1u, maxDimension);
		const double scale = std::min(
			1.0,
			static_cast<double>(safeMaxDimension) /
				static_cast<double>(std::max(sizes.raw_width, sizes.raw_height))
		);
		const unsigned previewWidth = std::max(
			1u,
			static_cast<unsigned>(std::ceil(static_cast<double>(sizes.raw_width) * scale))
		);
		const unsigned previewHeight = std::max(
			1u,
			static_cast<unsigned>(std::ceil(static_cast<double>(sizes.raw_height) * scale))
		);
		// A 150 MP Bayer preview otherwise needs another 308 MB in the
		// shared WASM heap alongside the sensor and the JS transfer buffer.
		// Every channel is written, so scratch rows need no zero-fill.
		const size_t rowSamples = size_t(previewWidth) * MOSAIC_CHANNELS;
		if (plan && (plan->left < 0 || plan->top < 0 || plan->left > plan->right || plan->top > plan->bottom ||
				plan->right > int(previewWidth) || plan->bottom > int(previewHeight))) {
			throw std::runtime_error("LibRaw: the color plan does not fit the mosaic");
		}
		// Corrected rows read their neighbors, so they need a second buffer.
		constexpr size_t scratchBytes = 32 * 1024 * 1024;
		const unsigned overlap = plan ? unsigned(plan->radius) : 0;
		const unsigned bandRows = std::min(previewHeight,
			std::max(1u, unsigned(scratchBytes / (plan ? 2 : 1) / (rowSamples * sizeof(uint16_t)))));
		std::unique_ptr<uint16_t[]> preview(new uint16_t[rowSamples * (bandRows + 2 * overlap)]);
		std::unique_ptr<uint16_t[]> corrected(plan ? new uint16_t[rowSamples * bandRows] : nullptr);
		const auto allocationStart = emscripten_get_now();
		// Readers can develop a shared result without copying it first.
		val pixels = shared
			? val::global("Uint16Array").new_(val::global("SharedArrayBuffer").new_(
				double(rowSamples * previewHeight * sizeof(uint16_t))))
			: val::global("Uint16Array").new_(rowSamples * previewHeight);
		double previewCopyMs = emscripten_get_now() - allocationStart;
		std::vector<unsigned> sourceLefts(previewWidth);
		std::vector<unsigned> sourceRights(previewWidth);
		std::vector<unsigned> sourceTops(previewHeight);
		std::vector<unsigned> sourceBottoms(previewHeight);
		for (unsigned previewX = 0; previewX < previewWidth; ++previewX) {
			sourceLefts[previewX] = static_cast<unsigned>(
				static_cast<uint64_t>(previewX) * sizes.raw_width / previewWidth
			);
			sourceRights[previewX] = std::max(
				sourceLefts[previewX] + 1,
				static_cast<unsigned>(
					static_cast<uint64_t>(previewX + 1) * sizes.raw_width / previewWidth
				)
			);
		}
		for (unsigned previewY = 0; previewY < previewHeight; ++previewY) {
			sourceTops[previewY] = static_cast<unsigned>(
				static_cast<uint64_t>(previewY) * sizes.raw_height / previewHeight
			);
			sourceBottoms[previewY] = std::max(
				sourceTops[previewY] + 1,
				static_cast<unsigned>(
					static_cast<uint64_t>(previewY + 1) * sizes.raw_height / previewHeight
				)
			);
		}


		// Exact Bayer half-resolution uses one complete 2x2 cell per output.
		// Resolve the pattern once; retain integer rounding and the mono channel.
		const unsigned filters = processor_->imgdata.idata.filters;
		bool bayerHalf = filters && filters != 9 && filters != 1 &&
			previewWidth * 2 == sizes.raw_width && previewHeight * 2 == sizes.raw_height;
		unsigned channelIndices[4][4] = {};
		for (unsigned phase = 0; bayerHalf && phase < 4; ++phase) {
			unsigned counts[3] = {};
			for (unsigned c = 0; c < 4; ++c) {
				const unsigned color = (filters >> ((((((phase * 2 + c / 2) << 1) & 14) + (c & 1)) << 1))) & 3;
				const unsigned channel = color == 3 ? 1 : color;
				channelIndices[phase][channel == 1 && counts[channel] ? 3 : channel] = c;
				++counts[channel];
			}
			bayerHalf = counts[0] == 1 && counts[1] == 2 && counts[2] == 1;
		}
		const bool xtransHalf = filters == 9 &&
			previewWidth * 2 == sizes.raw_width && previewHeight * 2 == sizes.raw_height;
		XtransHalfCell xtransCells[3][3];
		for (unsigned cell = 0; xtransHalf && cell < 9; ++cell) {
			xtransHalfCell(processor_->imgdata.idata.xtrans, cell / 3, cell % 3, xtransCells[cell / 3][cell % 3]);
		}
		unsigned bandTop = 0;
		const auto prepareRows = [&](unsigned first, unsigned last) {
		first += bandTop;
		last += bandTop;
		if (bayerHalf) {
			for (unsigned y = first; y < last; ++y) {
				const auto *row0 = reinterpret_cast<const uint16_t *>(
					reinterpret_cast<const uint8_t *>(raw.raw_image) + size_t(y * 2) * sourceRowBytes);
				const auto *row1 = reinterpret_cast<const uint16_t *>(
					reinterpret_cast<const uint8_t *>(row0) + sourceRowBytes);
				const unsigned *indices = channelIndices[y & 3];
				uint16_t *output = preview.get() + size_t(y - bandTop) * rowSamples;
				for (unsigned x = 0; x < previewWidth; ++x, output += 4) {
					const unsigned values[4] = {row0[x * 2], row0[x * 2 + 1], row1[x * 2], row1[x * 2 + 1]};
					output[0] = values[indices[0]];
					output[1] = (values[indices[1]] + values[indices[3]]) / 2;
					output[2] = values[indices[2]];
					output[3] = (values[0] + values[1] + values[2] + values[3]) / 4;
				}
			}
			return;
		}
		if (xtransHalf) {
			for (unsigned y = first; y < last; ++y) {
				const auto *row0 = reinterpret_cast<const uint16_t *>(
					reinterpret_cast<const uint8_t *>(raw.raw_image) + size_t(y * 2) * sourceRowBytes);
				const auto *row1 = reinterpret_cast<const uint16_t *>(
					reinterpret_cast<const uint8_t *>(row0) + sourceRowBytes);
				xtransHalfRow(xtransCells[y % 3], row0, row1, previewWidth,
					preview.get() + size_t(y - bandTop) * rowSamples);
			}
			return;
		}
		for (unsigned previewY = first; previewY < last; ++previewY) {
			const unsigned sourceTop = sourceTops[previewY];
			const unsigned sourceBottom = sourceBottoms[previewY];
			for (unsigned previewX = 0; previewX < previewWidth; ++previewX) {
				const unsigned sourceLeft = sourceLefts[previewX];
				const unsigned sourceRight = sourceRights[previewX];
				uint64_t channelSums[3] = {0, 0, 0};
				uint32_t channelCounts[3] = {0, 0, 0};
				uint64_t monoSum = 0;
				uint32_t monoCount = 0;

				// A complete 2x2 Bayer cell is enough to retain every channel.
				// X-Trans uses a 6x6 pattern; sample at most one such cell. This
				// keeps preview work proportional to output size instead of the
				// full sensor while canvas filtering handles final downscaling.
				const unsigned patternSize =
					processor_->imgdata.idata.filters == 9 ? 6u : 2u;
				const unsigned sampleBottom = std::min(
					sourceBottom,
					sourceTop + patternSize
				);
				const unsigned sampleRight = std::min(
					sourceRight,
					sourceLeft + patternSize
				);
				for (unsigned y = sourceTop; y < sampleBottom; ++y) {
					auto *sourceRow = reinterpret_cast<uint16_t*>(
						reinterpret_cast<uint8_t*>(raw.raw_image) +
						static_cast<size_t>(y) * sourceRowBytes
					);
					for (unsigned x = sourceLeft; x < sampleRight; ++x) {
						const uint16_t sample = sourceRow[x];
						monoSum += sample;
						++monoCount;
						const auto filters = processor_->imgdata.idata.filters;
						const int color = filters && filters != 9
							? static_cast<int>(
								(filters >> (((((y << 1) & 14) + (x & 1)) << 1))) & 3
							)
							: processor_->COLOR(y, x);
						const int channel = color == 0 ? 0 : color == 2 ? 2 :
							(color == 1 || color == 3) ? 1 : -1;
						if (channel >= 0) {
							channelSums[channel] += sample;
							++channelCounts[channel];
						}
					}
				}

				const uint16_t mono = monoCount
					? static_cast<uint16_t>(monoSum / monoCount)
					: 0;
				const size_t outputOffset =
					size_t(previewY - bandTop) * rowSamples + size_t(previewX) * 4u;
				for (int channel = 0; channel < 3; ++channel) {
					preview[outputOffset + channel] = channelCounts[channel]
						? static_cast<uint16_t>(channelSums[channel] / channelCounts[channel])
						: mono;
				}
				preview[outputOffset + 3] = mono;
			}
		}

		};
		unsigned preparationThreads = 1;
		for (unsigned outputTop = 0; outputTop < previewHeight; outputTop += bandRows) {
			const unsigned count = std::min(bandRows, previewHeight - outputTop);
			bandTop = outputTop - std::min(outputTop, overlap);
			const unsigned preparedRows = std::min(previewHeight, outputTop + count + overlap) - bandTop;
			preparationThreads = std::max(preparationThreads,
				parallelBlocks(preparedRows, rowSamples * preparedRows * sizeof(uint16_t), prepareRows));
			const size_t samples = rowSamples * count;
			if (plan) parallelBlocks(count, samples * sizeof(uint16_t), [&](unsigned first, unsigned last) {
				for (unsigned row = first; row < last; ++row) {
					const unsigned y = outputTop + row;
					correctMosaicChroma(preview.get() + size_t(y - bandTop) * rowSamples, previewWidth, int(y),
						*plan, corrected.get() + size_t(row) * rowSamples);
				}
			});
			// Only the owner touches JS, after all row writers have joined.
			const double copyStart = emscripten_get_now();
			pixels.call<void>("set", val(typed_memory_view(samples, plan ? corrected.get() : preview.get())),
				rowSamples * outputTop);
			previewCopyMs += emscripten_get_now() - copyStart;
		}
		const double preparationMs = emscripten_get_now() - preparationStart - previewCopyMs;

		val resultObj = val::object();
		resultObj.set("raw_height", sizes.raw_height);
		resultObj.set("raw_width", sizes.raw_width);
		resultObj.set("top_margin", sizes.top_margin);
		resultObj.set("left_margin", sizes.left_margin);
		resultObj.set("height", sizes.height);
		resultObj.set("width", sizes.width);
		resultObj.set("raw_pitch", static_cast<unsigned>(sourceRowBytes));
		resultObj.set("preview_width", previewWidth);
		resultObj.set("preview_height", previewHeight);
		resultObj.set("data", pixels);
		val timings = val::object();
		timings.set("unpackMs", unpackMs);
		timings.set("preparationMs", preparationMs);
		timings.set("preparationThreads", preparationThreads);
		timings.set("previewCopyMs", previewCopyMs);
		resultObj.set("timings", timings);

		return resultObj;
	}

	LibRaw* processor_ = nullptr;
	std::unique_ptr<uint8_t[]> buffer;
	size_t bufferSize = 0;
	std::unique_ptr<unsigned char[]> incrementalBuffer_;
	std::unique_ptr<IncrementalDatastream> incrementalStream_;
	alignas(4) uint32_t incrementalControl_[INPUT_CONTROL_WORDS] = {};
	size_t incrementalCapacity_ = 0;
	size_t incrementalExpectedSize_ = 0;
	bool isUnpacked = false;
	bool isProcessed = false;
	double inputCopyMs = 0;
	double identifyMs = 0;

	void openNativeBuffer() {
		const double identifyStart = emscripten_get_now();
		int ret = processor_->open_buffer(buffer.get(), bufferSize);
		identifyMs = emscripten_get_now() - identifyStart;
		if (ret != LIBRAW_SUCCESS) {
			throw std::runtime_error("LibRaw: open_buffer() failed with code " + std::to_string(ret));
		}
	}

	void ensureUnpacked() {
		if (isUnpacked) return;
		int ret = processor_->unpack();
		if (ret != LIBRAW_SUCCESS) {
			throw std::runtime_error("LibRaw: unpack() failed with code " + std::to_string(ret));
		}
		isUnpacked = true;
	}

	void processImage() {
		int ret = processor_->dcraw_process();
		if (ret != LIBRAW_SUCCESS) {
			throw std::runtime_error("LibRaw: dcraw_process() failed with code " + std::to_string(ret));
		}
		isProcessed = true;
	}

	val makeProcessedImage() {
		int memErr = 0;
		libraw_processed_image_t* out = processor_->dcraw_make_mem_image(&memErr);
		if (!out) {
			std::string msg = "LibRaw: dcraw_make_mem_image() produced no image";
			if (memErr != 0) {
				msg += std::string(" (code ") + std::to_string(memErr) + ": " + libraw_strerror(memErr) + ")";
			} else {
				msg += " — the decoder for this file's compression format may be unavailable in this build";
			}
			throw std::runtime_error(msg);
		}

		val resultObj = val::object();
		resultObj.set("height", out->height);
		resultObj.set("width", out->width);
		resultObj.set("colors", out->colors);
		resultObj.set("bits", out->bits);
		resultObj.set("dataSize", (unsigned int)out->data_size);
		resultObj.set("data", toJSTypedArray(out->bits, out->data_size, out->data));
		processor_->dcraw_clear_mem(out);
		return resultObj;
	}

	val makeProcessedPreview(unsigned maxDimension) {
		int memErr = 0;
		libraw_processed_image_t* out = processor_->dcraw_make_mem_image(&memErr);
		if (!out) {
			std::string msg = "LibRaw: dcraw_make_mem_image() produced no image";
			if (memErr != 0) {
				msg += std::string(" (code ") + std::to_string(memErr) + ": " + libraw_strerror(memErr) + ")";
			}
			throw std::runtime_error(msg);
		}

		if (out->width <= 0 || out->height <= 0 || out->colors <= 0) {
			processor_->dcraw_clear_mem(out);
			throw std::runtime_error("LibRaw: processed image has invalid dimensions");
		}
		const unsigned outputWidth = static_cast<unsigned>(out->width);
		const unsigned outputHeight = static_cast<unsigned>(out->height);
		const unsigned outputColors = static_cast<unsigned>(out->colors);
		const unsigned largestDimension = std::max(outputWidth, outputHeight);
		const double scale = largestDimension > maxDimension
			? static_cast<double>(maxDimension) / static_cast<double>(largestDimension)
			: 1.0;
		const unsigned previewWidth = std::max(
			1u,
			static_cast<unsigned>(std::round(static_cast<double>(outputWidth) * scale))
		);
		const unsigned previewHeight = std::max(
			1u,
			static_cast<unsigned>(std::round(static_cast<double>(outputHeight) * scale))
		);
		const unsigned bytesPerSample = out->bits == 16 ? 2u : 1u;
		const size_t bytesPerPixel = static_cast<size_t>(outputColors) * bytesPerSample;
		std::vector<uint8_t> preview(
			static_cast<size_t>(previewWidth) * previewHeight * bytesPerPixel
		);

		for (unsigned y = 0; y < previewHeight; ++y) {
			const unsigned sourceY = std::min(
				outputHeight - 1,
				static_cast<unsigned>(
					(static_cast<uint64_t>(2u * y + 1u) * outputHeight) /
					(2u * previewHeight)
				)
			);
			for (unsigned x = 0; x < previewWidth; ++x) {
				const unsigned sourceX = std::min(
					outputWidth - 1,
					static_cast<unsigned>(
						(static_cast<uint64_t>(2u * x + 1u) * outputWidth) /
						(2u * previewWidth)
					)
				);
				const size_t sourceOffset =
					(static_cast<size_t>(sourceY) * outputWidth + sourceX) *
					bytesPerPixel;
				const size_t destinationOffset =
					(static_cast<size_t>(y) * previewWidth + x) *
					bytesPerPixel;
				std::memcpy(
					preview.data() + destinationOffset,
					out->data + sourceOffset,
					bytesPerPixel
				);
			}
		}

		val resultObj = val::object();
		resultObj.set("height", previewHeight);
		resultObj.set("width", previewWidth);
		resultObj.set("colors", out->colors);
		resultObj.set("bits", out->bits);
		resultObj.set("dataSize", static_cast<unsigned>(preview.size()));
		resultObj.set(
			"data",
			toJSTypedArray(out->bits, preview.size(), preview.data())
		);
		processor_->dcraw_clear_mem(out);
		return resultObj;
	}

	void applySettings(const val& settings) {
		// If 'settings' is null or undefined, just skip
		if (settings.isNull() || settings.isUndefined()) {
			return;
		}

		if (settings.typeOf().as<std::string>() != "object") {
			return;
		}

		libraw_output_params_t &params = processor_->imgdata.params;

		// -- ARRAYS --
		if (settings.hasOwnProperty("greybox") && !settings["greybox"].isNull() && !settings["greybox"].isUndefined()) {
			val arr = settings["greybox"];
			if (arr["length"].as<unsigned>() == 4) {
				for (int i = 0; i < 4; i++) {
					params.greybox[i] = arr[i].as<unsigned>();
				}
			}
		}
		if (settings.hasOwnProperty("cropbox") && !settings["cropbox"].isNull() && !settings["cropbox"].isUndefined()) {
			val arr = settings["cropbox"];
			if (arr["length"].as<unsigned>() == 4) {
				for (int i = 0; i < 4; i++) {
					params.cropbox[i] = arr[i].as<unsigned>();
				}
			}
		}
		if (settings.hasOwnProperty("aber") && !settings["aber"].isNull() && !settings["aber"].isUndefined()) {
			val arr = settings["aber"];
			if (arr["length"].as<unsigned>() == 4) {
				for (int i = 0; i < 4; i++) {
					params.aber[i] = arr[i].as<double>();
				}
			}
		}
		if (settings.hasOwnProperty("gamm") && !settings["gamm"].isNull() && !settings["gamm"].isUndefined()) {
			val arr = settings["gamm"];
			if (arr["length"].as<unsigned>() == 6) {
				for (int i = 0; i < 6; i++) {
					params.gamm[i] = arr[i].as<double>();
				}
			}
		}
		if (settings.hasOwnProperty("userMul") && !settings["userMul"].isNull() && !settings["userMul"].isUndefined()) {
			val arr = settings["userMul"];
			if (arr["length"].as<unsigned>() == 4) {
				for (int i = 0; i < 4; i++) {
					params.user_mul[i] = arr[i].as<float>();
				}
			}
		}

		// -- FLOATS --
		if (settings.hasOwnProperty("bright")) {
			params.bright = settings["bright"].as<float>();
		}
		if (settings.hasOwnProperty("threshold")) {
			params.threshold = settings["threshold"].as<float>();
		}
		if (settings.hasOwnProperty("autoBrightThr")) {
			params.auto_bright_thr = settings["autoBrightThr"].as<float>();
		}
		if (settings.hasOwnProperty("adjustMaximumThr")) {
			params.adjust_maximum_thr = settings["adjustMaximumThr"].as<float>();
		}
		if (settings.hasOwnProperty("expShift")) {
			params.exp_shift = settings["expShift"].as<float>();
		}
		if (settings.hasOwnProperty("expPreser")) {
			params.exp_preser = settings["expPreser"].as<float>();
		}

		// -- INTEGERS --
		if (settings.hasOwnProperty("halfSize")) {
			params.half_size = settings["halfSize"].as<int>();
		}
		if (settings.hasOwnProperty("fourColorRgb")) {
			params.four_color_rgb = settings["fourColorRgb"].as<int>();
		}
		if (settings.hasOwnProperty("highlight")) {
			params.highlight = settings["highlight"].as<int>();
		}
		if (settings.hasOwnProperty("useAutoWb")) {
			params.use_auto_wb = settings["useAutoWb"].as<int>();
		}
		if (settings.hasOwnProperty("useCameraWb")) {
			params.use_camera_wb = settings["useCameraWb"].as<int>();
		}
		if (settings.hasOwnProperty("useCameraMatrix")) {
			params.use_camera_matrix = settings["useCameraMatrix"].as<int>();
		}
		if (settings.hasOwnProperty("outputColor")) {
			params.output_color = settings["outputColor"].as<int>();
		}
		if (settings.hasOwnProperty("outputBps")) {
			params.output_bps = settings["outputBps"].as<int>();
		}
		if (settings.hasOwnProperty("outputTiff")) {
			params.output_tiff = settings["outputTiff"].as<int>();
		}
		if (settings.hasOwnProperty("outputFlags")) {
			params.output_flags = settings["outputFlags"].as<int>();
		}
		if (settings.hasOwnProperty("userFlip")) {
			params.user_flip = settings["userFlip"].as<int>();
		}
		if (settings.hasOwnProperty("userQual")) {
			params.user_qual = settings["userQual"].as<int>();
		}
		if (settings.hasOwnProperty("userBlack")) {
			params.user_black = settings["userBlack"].as<int>();
		}
		if (settings.hasOwnProperty("userCblack")) {
			val arr = settings["userCblack"];
			if (arr["length"].as<unsigned>() == 4) {
				for (int i = 0; i < 4; i++) {
					params.user_cblack[i] = arr[i].as<int>();
				}
			}
		}
		if (settings.hasOwnProperty("userSat")) {
			params.user_sat = settings["userSat"].as<int>();
		}
		if (settings.hasOwnProperty("medPasses")) {
			params.med_passes = settings["medPasses"].as<int>();
		}
		if (settings.hasOwnProperty("noAutoBright")) {
			params.no_auto_bright = settings["noAutoBright"].as<int>();
		}
		if (settings.hasOwnProperty("useFujiRotate")) {
			params.use_fuji_rotate = settings["useFujiRotate"].as<int>();
		}
		if (settings.hasOwnProperty("greenMatching")) {
			params.green_matching = settings["greenMatching"].as<int>();
		}
		if (settings.hasOwnProperty("dcbIterations")) {
			params.dcb_iterations = settings["dcbIterations"].as<int>();
		}
		if (settings.hasOwnProperty("dcbEnhanceFl")) {
			params.dcb_enhance_fl = settings["dcbEnhanceFl"].as<int>();
		}
		if (settings.hasOwnProperty("fbddNoiserd")) {
			params.fbdd_noiserd = settings["fbddNoiserd"].as<int>();
		}
		if (settings.hasOwnProperty("expCorrec")) {
			params.exp_correc = settings["expCorrec"].as<int>();
		}
		if (settings.hasOwnProperty("noAutoScale")) {
			params.no_auto_scale = settings["noAutoScale"].as<int>();
		}
		if (settings.hasOwnProperty("noInterpolation")) {
			params.no_interpolation = settings["noInterpolation"].as<int>();
		}

		// -- STRINGS (C-strings) --
		if (settings.hasOwnProperty("outputProfile") && settings["outputProfile"].typeOf().as<std::string>()=="string") {
			setStringMember(params.output_profile, settings["outputProfile"].as<std::string>());
		}
		if (settings.hasOwnProperty("cameraProfile") && settings["cameraProfile"].typeOf().as<std::string>()=="string") {
			setStringMember(params.camera_profile, settings["cameraProfile"].as<std::string>());
		}
		if (settings.hasOwnProperty("badPixels") && settings["badPixels"].typeOf().as<std::string>()=="string") {
			setStringMember(params.bad_pixels, settings["badPixels"].as<std::string>());
		}
		if (settings.hasOwnProperty("darkFrame") && settings["darkFrame"].typeOf().as<std::string>()=="string") {
			setStringMember(params.dark_frame, settings["darkFrame"].as<std::string>());
		}
	}
	// Copy the complete input once; value-initializing a vector would first
	// zero every byte of a large RAW that this copy immediately overwrites.
	void copyInputToNativeBuffer(const val &jsBufLike) {
        const val Uint8Array = val::global("Uint8Array");
        const val ArrayBuffer = val::global("ArrayBuffer");

        // Normalize to a Uint8Array, whether the input is ArrayBuffer or any ArrayBufferView
        val u8 = jsBufLike.instanceof(Uint8Array)
                 ? jsBufLike
                 : (jsBufLike.instanceof(ArrayBuffer)
                      ? Uint8Array.new_(jsBufLike)
                      : Uint8Array.new_(jsBufLike["buffer"],
                                        jsBufLike["byteOffset"],
                                        jsBufLike["byteLength"]));

        const size_t n = u8["byteLength"].as<size_t>();
		buffer.reset();
		bufferSize = n;
		buffer.reset(new uint8_t[n]);

        // Create a Uint8Array view into WASM memory and copy JS -> WASM in one go
        val wasmView = val(emscripten::typed_memory_view(n, buffer.get()));
        wasmView.call<void>("set", u8);   // single memcpy under the hood
	}

    val toJSTypedArray(size_t bits, size_t data_size, uint8_t *data) {
        if (bits == 16) {
            unsigned length = (unsigned)data_size / 2;
            val typedArrayCtor = val::global("Uint16Array");
            val typedArray = typedArrayCtor.new_(val(length));
            val memView = val(typed_memory_view(length, (uint16_t*)data));
            typedArray.call<void>("set", memView);
            return typedArray;
        } else {
            val typedArrayCtor = val::global("Uint8Array");
            val typedArray = typedArrayCtor.new_(val((unsigned)data_size));
            val memView = val(typed_memory_view(data_size, (uint8_t*)data));
            typedArray.call<void>("set", memView);
            return typedArray;
        }
    }

	void setStringMember(char*& dest, const std::string& value) {
		if (dest) {
			delete[] dest;
			dest = nullptr;
		}
		if (!value.empty()) {
			dest = new char[value.size() + 1];
			std::strcpy(dest, value.c_str());
		}
	}

	void cleanupParamsStrings() {
		libraw_output_params_t &params = processor_->imgdata.params;

		if (params.output_profile) {
			delete[] params.output_profile;
			params.output_profile = nullptr;
		}
		if (params.camera_profile) {
			delete[] params.camera_profile;
			params.camera_profile = nullptr;
		}
		if (params.bad_pixels) {
			delete[] params.bad_pixels;
			params.bad_pixels = nullptr;
		}
		if (params.dark_frame) {
			delete[] params.dark_frame;
			params.dark_frame = nullptr;
		}
	}
};

EMSCRIPTEN_BINDINGS(libraw_module) {
	register_vector<uint8_t>("VectorUint8");
	class_<WASMLibRaw>("LibRaw")
		.constructor<>()
		.function("open", &WASMLibRaw::open)
		.function("allocateInput", &WASMLibRaw::allocateInput)
		.function("openInput", &WASMLibRaw::openInput)
		.function("beginIncrementalInput", &WASMLibRaw::beginIncrementalInput)
		.function("openIncrementalInput", &WASMLibRaw::openIncrementalInput)
		.function("resetIncrementalInput", &WASMLibRaw::resetIncrementalInput)
		.function("metadata", &WASMLibRaw::metadata)
        .function("imageData", &WASMLibRaw::imageData)
		.function("render", &WASMLibRaw::render)
		.function("renderPreview", &WASMLibRaw::renderPreview)
        .function("rawImageData", &WASMLibRaw::rawImageData)
		.function("rawImagePreview", &WASMLibRaw::rawImagePreview)
		.function("rawImageHalfPreview", &WASMLibRaw::rawImageHalfPreview)
		.function("rawImageBalancedPreview", &WASMLibRaw::rawImageBalancedPreview)
		.function("thumbnailData", &WASMLibRaw::thumbnailData);
}
