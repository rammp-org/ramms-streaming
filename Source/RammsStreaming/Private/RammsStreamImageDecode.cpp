// Copyright Epic Games, Inc. All Rights Reserved.

#include "RammsStreamImageDecode.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"

namespace RammsStreamImage
{
	ERammsStreamCompression GetImageCompression(const FRammsStreamMessage& Msg, const FString& FmtLower)
	{
		const ERammsStreamCompression Flagged = Msg.Header.GetCompression();
		if (Flagged != ERammsStreamCompression::None)
		{
			return Flagged;
		}
		if (FmtLower == TEXT("jpeg") || FmtLower == TEXT("jpg"))
		{
			return ERammsStreamCompression::JPEG;
		}
		if (FmtLower == TEXT("png"))
		{
			return ERammsStreamCompression::PNG;
		}
		return ERammsStreamCompression::None;
	}

	bool DecodeToBGRA8(IImageWrapperModule& ImageWrapper, const uint8* Data, int64 Size,
		TArray<uint8>& OutBGRA, int32& OutWidth, int32& OutHeight, FString& OutError)
	{
		OutWidth = 0;
		OutHeight = 0;
		if (!Data || Size <= 0)
		{
			OutError = TEXT("empty payload");
			return false;
		}
		const EImageFormat Format = ImageWrapper.DetectImageFormat(Data, Size);
		if (Format != EImageFormat::JPEG && Format != EImageFormat::PNG)
		{
			OutError = FString::Printf(TEXT("the %lld-byte payload is not a JPEG or PNG image"), Size);
			return false;
		}
		const TSharedPtr<IImageWrapper> Wrapper = ImageWrapper.CreateImageWrapper(Format);
		if (!Wrapper.IsValid() || !Wrapper->SetCompressed(Data, Size))
		{
			OutError = FString::Printf(TEXT("could not read the %s image"), Format == EImageFormat::JPEG ? TEXT("JPEG") : TEXT("PNG"));
			return false;
		}
		const int64 Width = Wrapper->GetWidth();
		const int64 Height = Wrapper->GetHeight();
		const int64 Bytes = Width * Height * 4;
		if (Width <= 0 || Height <= 0)
		{
			OutError = FString::Printf(TEXT("unusable image size %lldx%lld"), Width, Height);
			return false;
		}
		// Checked from the header, before anything is decoded: a small, highly compressible image can
		// claim a size whose pixels would exhaust memory.
		if (Width > MaxDecodedSide || Height > MaxDecodedSide || Width * Height > MaxDecodedPixels)
		{
			OutError = FString::Printf(TEXT("a %lldx%lld image is larger than the sink decodes (%d a side, %d pixels)"),
				Width, Height, MaxDecodedSide, MaxDecodedPixels);
			return false;
		}
		TArray64<uint8> Raw;
		if (!Wrapper->GetRaw(ERGBFormat::BGRA, 8, Raw) || Raw.Num() != Bytes)
		{
			OutError = FString::Printf(TEXT("could not decode the %lldx%lld %s image"), Width, Height,
				Format == EImageFormat::JPEG ? TEXT("JPEG") : TEXT("PNG"));
			return false;
		}
		OutBGRA.SetNumUninitialized(static_cast<int32>(Bytes));
		FMemory::Memcpy(OutBGRA.GetData(), Raw.GetData(), static_cast<SIZE_T>(Bytes));
		OutWidth = static_cast<int32>(Width);
		OutHeight = static_cast<int32>(Height);
		return true;
	}
} // namespace RammsStreamImage
