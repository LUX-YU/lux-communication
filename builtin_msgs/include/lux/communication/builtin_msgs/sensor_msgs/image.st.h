#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include <lux/communication/builtin_msgs/visibility.h>

namespace lux::communication::builtin_msgs::sensor_msgs
{
	class LUX_BUILTIN_MSGS_PUBLIC ImageS
	{
	public:
		ImageS();
		explicit ImageS(const char* path);
		// Allocate an UNINITIALIZED width*height*channels 8-bit buffer that the
		// producer fills in place via data() — the write-into counterpart of the
		// copying ctor below (skips one full-frame memcpy per image).
		ImageS(int width, int height, int channels);
		// copy
		ImageS(int width, int height, int channels, const void* data);
		// element_size = bytes per channel element (1=8U, 2=16U, 4=32F).
		ImageS(int width, int height, int channels, int element_size, const void* data);
		ImageS(const ImageS&);
		ImageS& operator=(const ImageS&);
		ImageS(ImageS&&) noexcept;
		ImageS& operator=(ImageS&&) noexcept;
		~ImageS();

		bool load(const char* path);
		// Load preserving native bit depth: 16-bit PNGs stay 16-bit (elementSize()==2),
		// everything else loads as 8-bit (elementSize()==1). Zero-copy: adopts the stb buffer.
		bool loadNative(const char* path);
		bool isLoaded() const;

		int width() const;
		int height() const;
		int channels() const;
		/// bytes per channel element (1=8U, 2=16U, 4=32F). 1 for legacy 8-bit images.
		int elementSize() const;
		const void* data() const;
		void* data();

		/// How many bytes an image of this shape holds; nothing when no
		/// image has this shape (a negative side, an element size below 1,
		/// more bytes than can be addressed).
		static std::optional<size_t> byteSize(int width, int height, int channels, int element_size);

		/// The bytes behind data(); 0 when the image has no pixels.
		size_t sizeBytes() const;

		/// Become an image of this shape whose pixels are still to be
		/// written (through data()).  The buffer is reused when the image
		/// already has this shape.  False — and the image is empty then —
		/// when no image has this shape, or there is no memory for it.
		bool allocate(int width, int height, int channels, int element_size = 1);

		/// Become an image of this shape with these @p size bytes as its
		/// pixels — what every wire format reads into.  The bytes come from
		/// another process or machine, so they must be exactly what the shape
		/// calls for: otherwise (or with no memory for them) the image is
		/// empty and false comes back.  No bytes at all make an empty image.
		bool assign(int width, int height, int channels, int element_size, const void* bytes, size_t size);

	private:
		/// load() and loadNative(): @p keep_depth keeps 16-bit PNGs 16-bit.
		bool decode(const char* path, bool keep_depth);

		int		_width{ 0 };
		int		_height{ 0 };
		int		_channels{ 0 };
		int		_element_size{ 1 };   // bytes per channel element (1=8U,2=16U,4=32F)
		void*	_data{ nullptr };
	};

	// ── What the communication library looks for (found by ADL) ──

	/// The name of the message, the same in every build and format.
	constexpr std::string_view lux_message_name(const ImageS*) noexcept
	{
		return "lux.communication.builtin_msgs.sensor_msgs.Image";
	}

	/// The image as bytes for another process: its shape, then its pixels
	/// as they lie in memory.  Reading checks that the two agree.
	LUX_BUILTIN_MSGS_PUBLIC size_t lux_serialized_size(const ImageS& image);
	LUX_BUILTIN_MSGS_PUBLIC size_t lux_serialize(const ImageS& image, void* dst, size_t max);
	LUX_BUILTIN_MSGS_PUBLIC bool   lux_deserialize(ImageS& image, const void* src, size_t len);

	/// Which form those bytes have: to be changed whenever lux_serialize
	/// writes something an older lux_deserialize would misread.
	constexpr uint64_t lux_serialize_fingerprint(const ImageS*) noexcept
	{
		return 1;
	}

	/// lux_deserialize sets the whole image (shape and pixels) and keeps the
	/// pixel buffer when the shape is the same: a receiver may read the next
	/// image into one it is done with.
	constexpr bool lux_deserialize_reuses(const ImageS*) noexcept
	{
		return true;
	}
}
