// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "Components/ActorComponent.h"
#include "CoreMinimal.h"
#include "Engine/TextureDefines.h"
#include "PixelFormat.h"
#include "RammsStreamProtocol.h"
#include "RammsStreamSinkComponent.generated.h"

class UTexture2D;
class IImageWrapperModule;
struct FRammsSinkDecodeOutbox;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_FourParams(FOnStreamFrameReceived, int32,
	ChannelID, UTexture2D*, Texture,
	const FString&, MetadataJson,
	ERammsStreamMessageType, MessageType);

/**
 * Component that receives image data from RMSS streaming clients and
 * creates UTexture2D objects for in-engine display.
 *
 * Listens for IMAGE_DATA messages on specified channels and converts
 * the pixel data into dynamic textures that can be used with materials,
 * UMG Image widgets, or the RammsCameraProvider system.
 *
 * An IMAGE_DATA frame may also carry a JPEG or PNG image (the header's
 * compression flag, or "fmt": "jpeg" / "png"; see RammsStreamImageDecode.h).
 * Those are decoded on a background task, one at a time per channel -- a
 * channel's newest frame waits while its previous one decodes, older waiting
 * ones are dropped -- and the decoded image becomes the channel's BGRA8
 * texture on the next tick, with its metadata's "fmt"/"w"/"h" saying so.
 */
UCLASS(ClassGroup = (RAMMS), meta = (BlueprintSpawnableComponent))
class RAMMSSTREAMING_API URammsStreamSinkComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	URammsStreamSinkComponent();

	/** Channels to listen for incoming frame data. Empty = listen to all. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "RAMMS|Streaming")
	TArray<int32> ListenChannels;

	/** Fired on game thread when a new frame texture is ready. */
	UPROPERTY(BlueprintAssignable, Category = "RAMMS|Streaming")
	FOnStreamFrameReceived OnFrameReceived;

	/** Get the most recently received texture for a channel. */
	UFUNCTION(BlueprintPure, Category = "RAMMS|Streaming")
	UTexture2D* GetLatestTexture(int32 ChannelID) const;

	/**
	 * Copy the latest raw pixel data for a channel into OutData.
	 * Returns true if data was available, false otherwise.
	 */
	bool GetLatestRawData(int32 ChannelID, TArray<uint8>& OutData) const;

	/** Get the pixel format of the latest raw data for a channel. */
	EPixelFormat GetLatestPixelFormat(int32 ChannelID) const;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void
	TickComponent(float DeltaTime, ELevelTick TickType,
		FActorComponentTickFunction* ThisTickFunction) override;

private:
	friend struct FRammsStreamSinkTestAccess;

	/** Pending frames to process on game thread (from server's message dispatch).
	 */
	FCriticalSection			PendingLock;
	TArray<FRammsStreamMessage> PendingFrames;

	/** Cached textures per channel. */
	UPROPERTY()
	TMap<int32, UTexture2D*> ChannelTextures;

	/** CPU-side raw frame data per channel (for PGM / CPU consumers). */
	TMap<int32, TArray<uint8>> ChannelRawData;

	/** Pixel format per channel. */
	TMap<int32, EPixelFormat> ChannelPixelFormats;

	/** Compressed frames: the background tasks' finished images (shared with them, so it outlives the
	 * component), the channels with a decode under way, and each one's newest frame waiting for it.
	 * The rest is game-thread only. */
	TSharedPtr<FRammsSinkDecodeOutbox, ESPMode::ThreadSafe> DecodeOutbox;
	TSet<int32>							   DecodingChannels;
	TMap<int32, FRammsStreamMessage>	   WaitingCompressed;
	TMap<int32, int32>					   DecodeFailures;
	/** ImageData frames' order across the two paths: each decode takes the next serial when launched, each raw
	 * ImageData frame shown on a channel too, so a decode that a raw frame overtook is dropped rather than shown
	 * over it. */
	uint64								   FrameSerial = 0;
	TMap<int32, uint64>					   LastRawFrameSerial;
	IImageWrapperModule*				   ImageWrapperModule = nullptr;

	/** Frames handed to the sink (the subsystem's dispatch, or a test), and processing them -- the body of TickComponent. */
	void QueueFrame(const FRammsStreamMessage& Message);
	void ProcessPendingFrames();

	/** Start decoding Msg's compressed image, or keep it as the channel's newest waiting frame if one is decoding. */
	void SubmitCompressedImage(const FRammsStreamMessage& Msg);
	void LaunchDecode(const FRammsStreamMessage& Msg);

	/** Make textures of the images the background tasks have finished, and start the next waiting ones. */
	void DeliverDecodedImages();

	/** A raw ImageData frame was just shown on Channel: older compressed frames for it, decoding or waiting,
	 * are stale. Not called for FrameDepth / FrameData, which are other streams. */
	void NoteRawFrame(int32 Channel);

	/** Called when the streaming subsystem receives a message. */
	void OnNativeStreamMessage(int32 ConnectionId,
		const FRammsStreamMessage&	 Message);

	/** Process a single IMAGE_DATA message into a texture. */
	void ProcessImageMessage(const FRammsStreamMessage& Msg);

	/** Process a FRAME_DEPTH message: float32 → grayscale BGRA8 texture. */
	void ProcessDepthMessage(const FRammsStreamMessage& Msg);

	/** Process a generic frame (FrameMotion / FrameData) using "fmt" metadata to
	 * pick pixel format. */
	void ProcessFrameDataMessage(const FRammsStreamMessage& Msg);

	/** Create or update a UTexture2D from BGRA8 pixel data. */
	UTexture2D* UpdateTexture(int32 ChannelID, const uint8* Data, int32 Width,
		int32 Height);

	/** Create or update a UTexture2D (R32F) from raw float32 depth data. */
	UTexture2D* UpdateDepthTexture(int32 ChannelID, const uint8* Data,
		int32 Width, int32 Height);

	/** Create or update a UTexture2D (G16 / uint16) from raw uint16 mm depth data. */
	UTexture2D* UpdateDepthTexture16(int32 ChannelID, const uint8* Data,
		int32 Width, int32 Height);

	/** Create or update a UTexture2D with an arbitrary pixel format. Filter: TF_Nearest for masks (class ids). */
	UTexture2D* UpdateGenericTexture(int32 ChannelID, const uint8* Data,
		int32 Width, int32 Height, EPixelFormat Format, bool bIsSRGB, TextureFilter Filter = TF_Bilinear);
};
