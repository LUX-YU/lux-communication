#include "lux/communication/builtin_msgs/sensor_msgs/image.st.h"

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#include <cstring>
#include <fstream>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

// libjpeg-turbo is optional (LUX_HAVE_LIBJPEG defined by CMake when found). When absent, the
// JPEG path falls back to the bundled stb_image decoder below.
#ifdef LUX_HAVE_LIBJPEG
#include <jpeglib.h>
#include <csetjmp>
#include <cstdio>
#endif

namespace lux::communication::builtin_msgs::sensor_msgs
{
	namespace
	{
		// Read a whole file into memory (one IO; shared by magic sniffing +
		// libjpeg/stb from-memory decode). Sized upfront + one read() call —
		// the istreambuf_iterator range ctor this replaces pulled the file one
		// byte at a time through the stream buffer and regrew the vector along
		// the way, which showed up as ~11 s of pure overhead per EuRoC run.
		std::vector<unsigned char> readAllBytes(const char* path)
		{
			std::ifstream f(path, std::ios::binary | std::ios::ate);
			if (!f) return {};
			const std::streamsize size = f.tellg();
			if (size <= 0) return {};
			std::vector<unsigned char> buf(static_cast<size_t>(size));
			f.seekg(0, std::ios::beg);
			f.read(reinterpret_cast<char*>(buf.data()), size);
			if (f.gcount() != size)
				buf.resize(static_cast<size_t>(f.gcount()));
			return buf;
		}

#ifdef LUX_HAVE_LIBJPEG
		// libjpeg errors return via setjmp instead of the default exit().
		struct JpegErrMgr { jpeg_error_mgr pub; std::jmp_buf jmp; };
		void jpegErrorExit(j_common_ptr cinfo)
		{
			std::longjmp(reinterpret_cast<JpegErrMgr*>(cinfo->err)->jmp, 1);
		}

		// Decode a JPEG with libjpeg-turbo into a STBI_MALLOC buffer (grayscale JPEG->1ch,
		// color->3ch RGB, matching stbi_load(...,0)'s native-channel behavior).
		// Key settings = OpenCV cv::imread defaults (JDCT_ISLOW exact IDCT + fancy upsampling
		// + JCS_RGB) -> bit-identical to cv::imread (measured 0 diff). Returns nullptr on failure.
		// The buffer is STBI_MALLOC'd so the existing stbi_image_free in the destructor frees
		// it correctly (same malloc/free family).
		unsigned char* decodeJpegTurbo(const unsigned char* buf, size_t size,
									   int* out_w, int* out_h, int* out_ch)
		{
			jpeg_decompress_struct cinfo{};
			JpegErrMgr jerr{};
			cinfo.err = jpeg_std_error(&jerr.pub);
			jerr.pub.error_exit = jpegErrorExit;
			if (setjmp(jerr.jmp)) { jpeg_destroy_decompress(&cinfo); return nullptr; }

			jpeg_create_decompress(&cinfo);
			jpeg_mem_src(&cinfo, buf, static_cast<unsigned long>(size));
			jpeg_read_header(&cinfo, TRUE);

			// Explicitly align with OpenCV defaults (also libjpeg's defaults; pinned here in
			// case libjpeg changes its defaults):
			cinfo.dct_method          = JDCT_ISLOW;   // exact integer IDCT
			cinfo.do_fancy_upsampling = TRUE;         // high-quality chroma upsampling
			const bool gray = (cinfo.jpeg_color_space == JCS_GRAYSCALE);
			cinfo.out_color_space = gray ? JCS_GRAYSCALE : JCS_RGB;

			jpeg_start_decompress(&cinfo);
			const int width  = static_cast<int>(cinfo.output_width);
			const int height = static_cast<int>(cinfo.output_height);
			const int comps  = cinfo.output_components;   // 1 (gray) or 3 (RGB)
			auto* out = static_cast<unsigned char*>(
				STBI_MALLOC(static_cast<size_t>(width) * height * comps));
			if (!out) { jpeg_destroy_decompress(&cinfo); return nullptr; }

			const int stride = width * comps;
			while (cinfo.output_scanline < cinfo.output_height)
			{
				unsigned char* row = out + static_cast<size_t>(cinfo.output_scanline) * stride;
				jpeg_read_scanlines(&cinfo, &row, 1);
			}
			jpeg_finish_decompress(&cinfo);
			jpeg_destroy_decompress(&cinfo);

			*out_w = width; *out_h = height; *out_ch = comps;
			return out;   // RGB (or grayscale), STBI_MALLOC'd
		}

		inline bool isJpeg(const std::vector<unsigned char>& b)
		{
			return b.size() >= 2 && b[0] == 0xFF && b[1] == 0xD8;   // SOI marker
		}
#endif // LUX_HAVE_LIBJPEG
	} // namespace

	ImageS::ImageS(){}

	ImageS::ImageS(const char* path)
	{
		load(path);
	}

	// Every way of making an image with pixels goes through allocate(): it
	// checks the shape and the allocation, and leaves the image empty when
	// either fails.

	ImageS::ImageS(int width, int height, int channels)
	{
		allocate(width, height, channels, 1); // deliberately uninitialized
	}

	ImageS::ImageS(int width, int height, int channels, const void* data)
		: ImageS(width, height, channels, 1, data)
	{
	}

	ImageS::ImageS(int width, int height, int channels, int element_size, const void* data)
	{
		if (allocate(width, height, channels, element_size) && _data)
		{
			memcpy(_data, data, sizeBytes());
		}
	}

	ImageS::ImageS(const ImageS& other)
	{
		*this = other;
	}

	ImageS& ImageS::operator=(const ImageS& other)
	{
		if (this == &other)
		{
			return *this;
		}
		if (!other._data)
		{
			// Nothing to copy: become what the other is, without a buffer
			// (isLoaded() of a copy says what it says of the original).
			if (_data)
			{
				STBI_FREE(_data);
				_data = nullptr;
			}
			_width		  = other._width;
			_height		  = other._height;
			_channels	  = other._channels;
			_element_size = other._element_size;
			return *this;
		}
		// The buffer is kept when the shape is the one it already has.
		if (allocate(other._width, other._height, other._channels, other._element_size) && _data)
		{
			memcpy(_data, other._data, sizeBytes());
		}
		return *this;
	}

	ImageS::ImageS(ImageS&& other) noexcept
	{
		_width = other._width;
		_height = other._height;
		_channels = other._channels;
		_element_size = other._element_size;
		_data = other._data;

		other._width = 0;
		other._height = 0;
		other._channels = 0;
		other._element_size = 1;
		other._data = nullptr;
	}

	ImageS& ImageS::operator=(ImageS&& other) noexcept
	{
		if (this == &other)
		{
			return *this;
		}
		if (_data)
		{
			STBI_FREE(_data);
		}

		_width = other._width;
		_height = other._height;
		_channels = other._channels;
		_element_size = other._element_size;
		_data = other._data;

		other._width = 0;
		other._height = 0;
		other._channels = 0;
		other._element_size = 1;
		other._data = nullptr;

		return *this;
	}

	bool ImageS::load(const char* path)
	{
		return decode(path, /*keep_depth=*/false);
	}

	bool ImageS::loadNative(const char* path)
	{
		return decode(path, /*keep_depth=*/true);
	}

	bool ImageS::decode(const char* path, bool keep_depth)
	{
		if (_data)
		{
			stbi_image_free(_data);
			_data = nullptr;
		}

		// Read once.  When libjpeg is available, JPEG (FF D8; always 8-bit) goes
		// to libjpeg-turbo (bit-identical to cv::imread); otherwise, or when
		// that fails, everything goes through stb.
		std::vector<unsigned char> file = readAllBytes(path);
#ifdef LUX_HAVE_LIBJPEG
		if (isJpeg(file))
		{
			_data = decodeJpegTurbo(file.data(), file.size(), &_width, &_height, &_channels);
			if (_data)
			{
				_element_size = 1;
				return true;
			}
		}
#endif
		const int size = static_cast<int>(file.size());
		if (keep_depth && stbi_is_16_bit_from_memory(file.data(), size))
		{
			// 16-bit PNGs stay 16-bit.
			_data		  = stbi_load_16_from_memory(file.data(), size, &_width, &_height, &_channels, 0);
			_element_size = 2;
		}
		else
		{
			_data		  = stbi_load_from_memory(file.data(), size, &_width, &_height, &_channels, 0);
			_element_size = 1;
		}

		if (!_data)
		{
			_width		  = 0;
			_height		  = 0;
			_channels	  = 0;
			_element_size = 1;
			return false;
		}
		return true;
	}

	ImageS::~ImageS()
	{
		if (_data) {
			stbi_image_free(_data);
		}
	}

	bool ImageS::isLoaded() const
	{
		return _data;
	}

	int ImageS::width() const
	{
		return _width;
	}

	int ImageS::height() const
	{
		return _height;
	}

	int ImageS::channels() const
	{
		return _channels;
	}

	int ImageS::elementSize() const
	{
		return _element_size;
	}

	const void* ImageS::data() const
	{
		return _data;
	}

	void* ImageS::data()
	{
		return _data;
	}

	std::optional<size_t> ImageS::byteSize(int width, int height, int channels, int element_size)
	{
		if (width < 0 || height < 0 || channels < 0 || element_size <= 0)
		{
			return std::nullopt;
		}
		size_t bytes = 1;
		for (const int side : { width, height, channels, element_size })
		{
			const auto factor = static_cast<size_t>(side);
			if (factor != 0 && bytes > std::numeric_limits<size_t>::max() / factor)
			{
				return std::nullopt;
			}
			bytes *= factor;
		}
		return bytes;
	}

	size_t ImageS::sizeBytes() const
	{
		if (!_data)
		{
			return 0;
		}
		return byteSize(_width, _height, _channels, _element_size).value_or(0);
	}

	bool ImageS::allocate(int width, int height, int channels, int element_size)
	{
		const auto bytes = byteSize(width, height, channels, element_size);
		if (!bytes)
		{
			*this = ImageS();
			return false;
		}

		// The buffer is kept when the shape is the one it already has.
		const bool same_shape = _data && _width == width && _height == height &&
								_channels == channels && _element_size == element_size;
		if (same_shape)
		{
			return true;
		}

		void* buffer = *bytes ? STBI_MALLOC(*bytes) : nullptr;
		if (*bytes && !buffer)
		{
			*this = ImageS();
			return false;
		}
		if (_data)
		{
			STBI_FREE(_data);
		}
		_data		  = buffer;
		_width		  = width;
		_height		  = height;
		_channels	  = channels;
		_element_size = element_size;
		return true;
	}

	bool ImageS::assign(int width, int height, int channels, int element_size, const void* bytes, size_t size)
	{
		const auto expected = byteSize(width, height, channels, element_size);
		if (!expected || *expected != size)
		{
			*this = ImageS();
			return false;
		}
		if (size == 0)
		{
			*this = ImageS(); // an image that had no pixels when it was sent
			return true;
		}
		if (!allocate(width, height, channels, element_size))
		{
			return false; // no memory for it; the image is empty
		}
		std::memcpy(_data, bytes, size);
		return true;
	}

	// ── The image as bytes for another process of this machine ──
	//
	// Four ints (width, height, channels, element size), then the pixels as
	// they lie in memory.  One copy on each side, and nothing to link.

	namespace
	{
		constexpr size_t kNativeHeader = 4 * sizeof(int32_t);
	}

	size_t lux_serialized_size(const ImageS& image)
	{
		return kNativeHeader + image.sizeBytes();
	}

	size_t lux_serialize(const ImageS& image, void* dst, size_t max)
	{
		const size_t pixels = image.sizeBytes();
		if (max < kNativeHeader + pixels)
		{
			return 0;
		}
		// The shape of what follows.  An image without pixels is written as
		// the empty image, whatever its sides claim.
		const int32_t shape[4]	= { image.width(), image.height(), image.channels(), image.elementSize() };
		const int32_t empty[4]	= { 0, 0, 0, 1 };
		const int32_t* header	= pixels ? shape : empty;
		std::memcpy(dst, header, kNativeHeader);
		if (pixels)
		{
			std::memcpy(static_cast<char*>(dst) + kNativeHeader, image.data(), pixels);
		}
		return kNativeHeader + pixels;
	}

	bool lux_deserialize(ImageS& image, const void* src, size_t len)
	{
		if (len < kNativeHeader)
		{
			return false;
		}
		int32_t header[4];
		std::memcpy(header, src, kNativeHeader);
		return image.assign(header[0], header[1], header[2], header[3],
							static_cast<const char*>(src) + kNativeHeader, len - kNativeHeader);
	}
}
