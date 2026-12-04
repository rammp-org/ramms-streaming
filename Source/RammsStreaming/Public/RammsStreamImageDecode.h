// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "RammsStreamProtocol.h"

class IImageWrapperModule;

/**
 * Compressed images in IMAGE_DATA frames.
 *
 * A producer that already has its camera's frames as JPEG (a ROS
 * sensor_msgs/CompressedImage, the robot's fisheyes) can send them as they
 * are -- about 110 KB a 1280x800 frame instead of 4 MB of BGRA -- and
 * URammsStreamSinkComponent decodes them, on a background task, into the same
 * BGRA8 texture a raw frame makes.
 *
 * A frame is compressed when its header says so (the JPEG or PNG compression
 * flag, what ramms_tools' StreamSender.send_image(compression=...) sets) or
 * when its metadata "fmt" is "jpeg", "jpg" or "png". Its "w"/"h" may be left
 * out: the image's own size is used.
 */
namespace RammsStreamImage
{
	/** How Msg's image payload is compressed: the header's compression flag, else the lowercase metadata "fmt"
	 * ("jpeg"/"jpg" -> JPEG, "png" -> PNG); None for raw pixels. LZ4 is reported as such (not decoded here). */
	RAMMSSTREAMING_API ERammsStreamCompression GetImageCompression(const FRammsStreamMessage& Msg, const FString& FmtLower);

	/**
	 * Decodes a JPEG or PNG image to tightly packed BGRA8 (Width * Height * 4 bytes, alpha 255 for JPEG).
	 * Safe on any thread, given the ImageWrapper module loaded beforehand (on the game thread).
	 * Returns false, with OutError saying why, for anything else or a corrupt image.
	 */
	RAMMSSTREAMING_API bool DecodeToBGRA8(IImageWrapperModule& ImageWrapper, const uint8* Data, int64 Size,
		TArray<uint8>& OutBGRA, int32& OutWidth, int32& OutHeight, FString& OutError);
} // namespace RammsStreamImage
