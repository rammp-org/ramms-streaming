// Tests for RMSS sending: the outbound queue policy, subscriptions (no frames before Subscribe), a server that never
// waits on a slow client, a port another listener holds, and the camera frames a stream source builds.
//
// The server tests run a real FRammsStreamServer on a free loopback port with real client sockets.

#include "CoreMinimal.h"
#include "CameraCaptureSegmentation.h"
#include "CameraCaptureSubsystem.h"
#include "Common/TcpSocketBuilder.h"
#include "Dom/JsonObject.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "IPAddress.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"
#include "RammsCameraStreams.h"
#include "RammsStreamConnection.h"
#include "RammsStreamImageDecode.h"
#include "RammsStreamMeshBlocks.h"
#include "RammsStreamSinkComponent.h"
#include "RammsStreamProtocol.h"
#include "RammsStreamServer.h"
#include "RammsStreamSourceComponent.h"
#include "RammsStreamingSubsystem.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "SocketSubsystem.h"
#include "Sockets.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace RammsStreamingTests
{
	TSharedRef<FRammsStreamMessage> MakeFrame(ERammsStreamMessageType Type, uint16 Channel, int32 PayloadBytes = 16)
	{
		TSharedRef<FRammsStreamMessage> Msg = MakeShared<FRammsStreamMessage>();
		Msg->Header.MessageType = Type;
		Msg->Header.ChannelID = Channel;
		Msg->Payload.SetNumZeroed(PayloadBytes);
		Msg->Header.PayloadLen = static_cast<uint32>(PayloadBytes);
		return Msg;
	}

	/** A blocking TCP client connected to the server's loopback port, or null. */
	FSocket* ConnectClient(uint16 Port, int32 ReceiveBufferBytes)
	{
		FSocket* Socket = FTcpSocketBuilder(TEXT("RammsStreamingTestClient"))
							  .AsBlocking()
							  .WithReceiveBufferSize(ReceiveBufferBytes)
							  .Build();
		if (!Socket)
		{
			return nullptr;
		}
		const TSharedRef<FInternetAddr> Server = FIPv4Endpoint(FIPv4Address(127, 0, 0, 1), Port).ToInternetAddr();
		if (!Socket->Connect(*Server))
		{
			ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
			return nullptr;
		}
		return Socket;
	}

	void CloseClient(FSocket*& Socket)
	{
		if (Socket)
		{
			Socket->Close();
			ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->DestroySocket(Socket);
			Socket = nullptr;
		}
	}

	/** Read what has arrived (without waiting) and count the complete RMSS messages in it. */
	int32 DrainMessages(FSocket& Socket, TArray<uint8>& Buffer, TArray<FRammsStreamHeader>& OutHeaders)
	{
		uint32 Pending = 0;
		while (Socket.HasPendingData(Pending) && Pending > 0)
		{
			const int32 Old = Buffer.Num();
			Buffer.SetNumUninitialized(Old + static_cast<int32>(FMath::Min<uint32>(Pending, 4u * 1024u * 1024u)));
			int32 Read = 0;
			if (!Socket.Recv(Buffer.GetData() + Old, Buffer.Num() - Old, Read))
			{
				Buffer.SetNum(Old);
				break;
			}
			Buffer.SetNum(Old + Read);
		}
		int32 Offset = 0;
		int32 Parsed = 0;
		while (Offset < Buffer.Num())
		{
			FRammsStreamMessage Msg;
			int32				Consumed = 0;
			if (!FRammsStreamMessage::Deserialize(Buffer.GetData() + Offset, Buffer.Num() - Offset, Msg, Consumed))
			{
				break;
			}
			OutHeaders.Add(Msg.Header);
			Offset += Consumed;
			++Parsed;
		}
		Buffer.RemoveAt(0, Offset);
		return Parsed;
	}

	bool WaitFor(TFunctionRef<bool()> Condition, double TimeoutSeconds)
	{
		const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
		while (!Condition())
		{
			if (FPlatformTime::Seconds() > Deadline)
			{
				return false;
			}
			FPlatformProcess::Sleep(0.005f);
		}
		return true;
	}

	TSharedPtr<FJsonObject> ParseJson(const FString& Json)
	{
		TSharedPtr<FJsonObject>			Obj;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Json);
		return FJsonSerializer::Deserialize(Reader, Obj) ? Obj : nullptr;
	}

	/** Send one control message (Subscribe, Unsubscribe, Ping) with this metadata JSON from a client. */
	bool SendControl(FSocket& Socket, ERammsStreamMessageType Type, const FString& Json)
	{
		FRammsStreamMessage Msg;
		Msg.Header.MessageType = Type;
		if (!Json.IsEmpty())
		{
			Msg.SetMetadataString(Json);
		}
		const TArray<uint8> Bytes = Msg.Serialize();
		int32				Total = 0;
		while (Total < Bytes.Num())
		{
			int32 Sent = 0;
			if (!Socket.Send(Bytes.GetData() + Total, Bytes.Num() - Total, Sent) || Sent <= 0)
			{
				return false;
			}
			Total += Sent;
		}
		return true;
	}

	int32 CountOf(const TArray<FRammsStreamHeader>& Headers, ERammsStreamMessageType Type)
	{
		int32 Count = 0;
		for (const FRammsStreamHeader& Header : Headers)
		{
			Count += Header.MessageType == Type ? 1 : 0;
		}
		return Count;
	}

	/**
	 * Send a control message, then a Ping, and tick the server until the client has the Ping back: the server
	 * handles one client's messages in order, so the first one has been applied by then.
	 */
	bool Request(FRammsStreamServer& Server, FSocket& Client, ERammsStreamMessageType Type, const FString& Json,
		TArray<uint8>& Buffer, TArray<FRammsStreamHeader>& Received)
	{
		const int32 PongsBefore = CountOf(Received, ERammsStreamMessageType::Ping);
		if ((Type != ERammsStreamMessageType::Ping && !SendControl(Client, Type, Json))
			|| !SendControl(Client, ERammsStreamMessageType::Ping, FString()))
		{
			return false;
		}
		return WaitFor([&]() {
			Server.Tick();
			DrainMessages(Client, Buffer, Received);
			return CountOf(Received, ERammsStreamMessageType::Ping) > PongsBefore;
		},
			3.0);
	}

	/** The frames (not acks or pongs) among Headers on Channel. */
	int32 FramesOn(const TArray<FRammsStreamHeader>& Headers, uint16 Channel)
	{
		int32 Count = 0;
		for (const FRammsStreamHeader& Header : Headers)
		{
			Count += (Header.ChannelID == Channel && GetFrameCategory(Header.MessageType) != ERammsFrameCategory::Control) ? 1 : 0;
		}
		return Count;
	}
} // namespace RammsStreamingTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingQueueLatestPerStream, "Ramms.Streaming.Queue.LatestPerStream",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingQueueLatestPerStream::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingTests;

	// No socket: only the queue is exercised.
	FRammsStreamConnection					Conn(nullptr, 1);
	TArray<TSharedRef<FRammsStreamMessage>> Queued;

	// One camera's four streams are four channels: none pushes another out.
	int32 Dropped = 0;
	Conn.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameRGB, 0), true, &Dropped);
	Conn.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameDepth, 100), true, &Dropped);
	Conn.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameMotion, 200), true, &Dropped);
	Conn.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameData, 300), true, &Dropped);
	Conn.GetQueuedOutbound(Queued);
	TestEqual(TEXT("all four streams of a camera queued"), Queued.Num(), 4);
	TestEqual(TEXT("nothing dropped"), Dropped, 0);
	TestTrue(TEXT("colour kept"), Queued.Num() > 0 && Queued[0]->Header.ChannelID == 0);

	// A newer frame of a stream takes the waiting one's place -- in place, so the stream keeps its turn. Moved to the
	// back instead, the stream queued last in each tick (the mask) would never be reached by a client that can take
	// only part of a tick's frames.
	const TSharedRef<FRammsStreamMessage> NewerDepth = MakeFrame(ERammsStreamMessageType::FrameDepth, 100);
	Conn.EnqueueOutbound(NewerDepth, true, &Dropped);
	Conn.GetQueuedOutbound(Queued);
	TestEqual(TEXT("replaced, not added"), Queued.Num(), 4);
	TestEqual(TEXT("the older depth frame dropped"), Dropped, 1);
	TestTrue(TEXT("the newer depth frame in the older one's place"), Queued.Num() == 4 && &Queued[1].Get() == &NewerDepth.Get());
	TestTrue(TEXT("the streams queued after it keep their turn"),
		Queued.Num() == 4 && Queued[2]->Header.ChannelID == 200 && Queued[3]->Header.ChannelID == 300);

	// Several cameras on one channel (a source with a substring filter) are different streams: their stream keys
	// keep them apart, and each keeps its latest frame.
	FRammsStreamConnection				  Shared(nullptr, 4);
	const uint64						  FrontKey = URammsStreamingSubsystem::MakeStreamKey(TEXT("camera/front/color"), TEXT("/A"), TEXT("A::front"));
	const uint64						  RearKey = URammsStreamingSubsystem::MakeStreamKey(TEXT("camera/rear/color"), TEXT("/A"), TEXT("A::rear"));
	const TSharedRef<FRammsStreamMessage> Front = MakeFrame(ERammsStreamMessageType::FrameRGB, 5);
	const TSharedRef<FRammsStreamMessage> Rear = MakeFrame(ERammsStreamMessageType::FrameRGB, 5);
	TestTrue(TEXT("two cameras, two keys"), FrontKey != 0 && RearKey != 0 && FrontKey != RearKey);
	Shared.EnqueueOutbound(Front, true, &Dropped, FrontKey);
	Shared.EnqueueOutbound(Rear, true, &Dropped, RearKey);
	Shared.GetQueuedOutbound(Queued);
	TestEqual(TEXT("both cameras queued on the one channel"), Queued.Num(), 2);
	TestEqual(TEXT("the second camera dropped nothing"), Dropped, 0);
	const TSharedRef<FRammsStreamMessage> NewerFront = MakeFrame(ERammsStreamMessageType::FrameRGB, 5);
	Shared.EnqueueOutbound(NewerFront, true, &Dropped, FrontKey);
	Shared.GetQueuedOutbound(Queued);
	TestTrue(TEXT("a camera's newer frame replaces only its own"),
		Queued.Num() == 2 && &Queued[0].Get() == &NewerFront.Get() && &Queued[1].Get() == &Rear.Get());

	// Control messages are never replaced or pushed out.
	FRammsStreamConnection Small(nullptr, 2);
	Small.MaxOutboundQueueSize = 2;
	Small.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::Ack, 0, 0), true, &Dropped);
	Small.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::Ack, 0, 0), true, &Dropped);
	Small.GetQueuedOutbound(Queued);
	TestEqual(TEXT("two acks on one channel both kept"), Queued.Num(), 2);
	TestFalse(TEXT("a queue full of acks refuses a frame"), Small.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameRGB, 1), true, &Dropped));
	Small.GetQueuedOutbound(Queued);
	TestTrue(TEXT("and keeps the acks"), Queued.Num() == 2 && Queued[0]->Header.MessageType == ERammsStreamMessageType::Ack && Queued[1]->Header.MessageType == ERammsStreamMessageType::Ack);
	TestEqual(TEXT("the refused frame counts as dropped"), Dropped, 1);

	// Full: the oldest frame makes room, an ack stays.
	FRammsStreamConnection Full(nullptr, 3);
	Full.MaxOutboundQueueSize = 3;
	Full.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::Ack, 0, 0));
	Full.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameRGB, 1));
	Full.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameRGB, 2));
	Full.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameRGB, 3), true, &Dropped);
	Full.GetQueuedOutbound(Queued);
	TestEqual(TEXT("at capacity"), Queued.Num(), 3);
	TestTrue(TEXT("the ack kept"), Queued.Num() == 3 && Queued[0]->Header.MessageType == ERammsStreamMessageType::Ack);
	TestTrue(TEXT("the oldest frame (channel 1) dropped"), Queued.Num() == 3 && Queued[1]->Header.ChannelID == 2 && Queued[2]->Header.ChannelID == 3);

	// Without bDropOldest a full queue refuses.
	TestFalse(TEXT("refused when full and not dropping"), Full.EnqueueOutbound(MakeFrame(ERammsStreamMessageType::FrameRGB, 4), false, &Dropped));
	TestEqual(TEXT("the refused message counts as dropped"), Dropped, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingSubscriptions, "Ramms.Streaming.Server.NoFramesBeforeSubscribe",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingSubscriptions::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingTests;
	// The viewer stops reading at the end; should the machine be slow enough for that to count as a stall, say so.
	AddExpectedMessagePlain(TEXT("RMSS: Dropping connection"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);

	FRammsStreamServer Server(0, 4);
	if (!TestTrue(TEXT("server listens on a free port"), Server.StartListening()))
	{
		return false;
	}
	const uint16 Port = Server.GetPort();

	// Sender only sends (an image feed into UE: it never subscribes and never reads frames); Viewer subscribes.
	FSocket* Sender = ConnectClient(Port, 64 * 1024);
	FSocket* Viewer = ConnectClient(Port, 4 * 1024 * 1024);
	if (!TestNotNull(TEXT("sender connects"), Sender) || !TestNotNull(TEXT("viewer connects"), Viewer))
	{
		CloseClient(Sender);
		CloseClient(Viewer);
		Server.StopListening();
		return false;
	}
	TestTrue(TEXT("both clients accepted"), WaitFor([&Server]() { return Server.GetConnectionCount() == 2; }, 3.0));

	TArray<uint8>			   SenderBuffer, ViewerBuffer;
	TArray<FRammsStreamHeader> SenderGot, ViewerGot;
	const auto				   Broadcast = [&Server](uint16 Channel, int32 Bytes) {
		Server.BroadcastToSubscribers(MakeFrame(ERammsStreamMessageType::FrameRGB, Channel, Bytes));
	};

	// Nobody has subscribed: no channel is wanted, and a frame goes to nobody.
	TestFalse(TEXT("no subscriber before any Subscribe"), Server.HasSubscriber(1));
	Broadcast(1, 1024);
	FPlatformProcess::Sleep(0.2f);
	uint32 Pending = 0;
	TestTrue(TEXT("the viewer is sent nothing before it subscribes"), !Viewer->HasPendingData(Pending) || Pending == 0);

	// A client that never subscribed still gets the replies to its own requests.
	TestTrue(TEXT("a pong to a client that never subscribed"), Request(Server, *Sender, ERammsStreamMessageType::Ping, FString(), SenderBuffer, SenderGot));

	// Subscribed to channel 1: that channel only.
	TestTrue(TEXT("subscribe to channel 1"), Request(Server, *Viewer, ERammsStreamMessageType::Subscribe, TEXT("{\"channels\": [1]}"), ViewerBuffer, ViewerGot));
	TestEqual(TEXT("the subscription is acknowledged"), CountOf(ViewerGot, ERammsStreamMessageType::Ack), 1);
	TestTrue(TEXT("channel 1 wanted"), Server.HasSubscriber(1));
	TestFalse(TEXT("channel 2 not"), Server.HasSubscriber(2));
	Broadcast(2, 1024);
	Broadcast(1, 1024);
	TestTrue(TEXT("the viewer gets its channel"), WaitFor([&]() {
		DrainMessages(*Viewer, ViewerBuffer, ViewerGot);
		return FramesOn(ViewerGot, 1) > 0;
	},
													  3.0));
	TestEqual(TEXT("and not another"), FramesOn(ViewerGot, 2), 0);

	// Unsubscribing the last listed channel leaves nothing, never "every channel".
	TestTrue(TEXT("unsubscribe channel 1"), Request(Server, *Viewer, ERammsStreamMessageType::Unsubscribe, TEXT("{\"channels\": [1]}"), ViewerBuffer, ViewerGot));
	TestFalse(TEXT("channel 1 no longer wanted"), Server.HasSubscriber(1));
	TestFalse(TEXT("nor any other"), Server.HasSubscriber(2));

	// Subscribe without a list (an empty one alike): every channel; Unsubscribe with a list takes those out of it.
	TestTrue(TEXT("subscribe to everything"), Request(Server, *Viewer, ERammsStreamMessageType::Subscribe, TEXT("{\"channels\": []}"), ViewerBuffer, ViewerGot));
	TestTrue(TEXT("every channel wanted"), Server.HasSubscriber(2) && Server.HasSubscriber(7) && Server.HasSubscriber(65535));
	TestTrue(TEXT("unsubscribe channel 7"), Request(Server, *Viewer, ERammsStreamMessageType::Unsubscribe, TEXT("{\"channels\": [7]}"), ViewerBuffer, ViewerGot));
	TestFalse(TEXT("channel 7 taken out"), Server.HasSubscriber(7));
	TestTrue(TEXT("the rest still wanted"), Server.HasSubscriber(2));
	TestTrue(TEXT("subscribe channel 7 again"), Request(Server, *Viewer, ERammsStreamMessageType::Subscribe, TEXT("{\"channels\": [7]}"), ViewerBuffer, ViewerGot));
	TestTrue(TEXT("channel 7 back"), Server.HasSubscriber(7));

	// Unsubscribe without a list: nothing at all.
	TestTrue(TEXT("unsubscribe everything"), Request(Server, *Viewer, ERammsStreamMessageType::Unsubscribe, TEXT("{}"), ViewerBuffer, ViewerGot));
	TestFalse(TEXT("nothing wanted"), Server.HasSubscriber(2) || Server.HasSubscriber(7));

	// A Subscribe with no metadata at all reads as {}: every channel.
	TestTrue(TEXT("bare subscribe"), Request(Server, *Viewer, ERammsStreamMessageType::Subscribe, FString(), ViewerBuffer, ViewerGot));
	TestTrue(TEXT("every channel wanted again"), Server.HasSubscriber(3));

	// Megabytes of frames later the sender, which never subscribed and reads nothing, has been queued nothing: it is
	// neither filled up nor dropped for not reading.
	for (int32 i = 0; i < 20; ++i)
	{
		Broadcast(1, 2 * 1024 * 1024);
		DrainMessages(*Viewer, ViewerBuffer, ViewerGot);
		FPlatformProcess::Sleep(0.002f);
	}
	FPlatformProcess::Sleep(0.2f);
	Server.Tick();
	Pending = 0;
	TestTrue(TEXT("the sender was sent no frame"), !Sender->HasPendingData(Pending) || Pending == 0);
	TestEqual(TEXT("the sender is still connected"), Server.GetConnectionCount(), 2);

	// The statistics count both ways.
	TestTrue(TEXT("bytes sent are counted"), Server.GetStats().TotalBytesSent.Load() > 0);
	TestTrue(TEXT("bytes received are counted"), Server.GetStats().TotalBytesReceived.Load() > 0);

	// This run subscribes, unsubscribes and pings, and never sends an inbound FRAME: the two
	// counters have to disagree, or FramesReceived is counting control traffic and a client that
	// only keeps its connection alive would read as a robot streaming.
	TestTrue(TEXT("inbound control messages are counted"), Server.GetStats().MessagesReceived.Load() > 0);
	TestEqual(TEXT("control messages are not counted as frames"),
		static_cast<int32>(Server.GetStats().FramesReceived.Load()), 0);

	Server.StopListening();
	CloseClient(Sender);
	CloseClient(Viewer);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingServerClosedClient, "Ramms.Streaming.Server.DeliversWhatAClosedClientSent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingServerClosedClient::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingTests;
	FRammsStreamServer Server(0, 4);
	if (!TestTrue(TEXT("server listens on a free port"), Server.StartListening()))
	{
		return false;
	}
	int32 Got = 0;
	Server.OnMessageReceived.BindLambda([&Got](uint32, const FRammsStreamMessage& Msg) { Got += Msg.Header.ChannelID == 200 ? 1 : 0; });

	// A sender that writes and hangs up at once, as `ramms-map clear` does.
	FSocket* Client = ConnectClient(Server.GetPort(), 64 * 1024);
	if (!TestNotNull(TEXT("client connects"), Client))
	{
		Server.StopListening();
		return false;
	}
	TestTrue(TEXT("accepted"), WaitFor([&Server]() { return Server.GetConnectionCount() == 1; }, 3.0));
	for (int32 i = 0; i < 5; ++i)
	{
		const TArray<uint8> Bytes = MakeFrame(ERammsStreamMessageType::MeshBlocks, 200, 1000)->Serialize();
		int32				Total = 0, Sent = 0;
		while (Total < Bytes.Num() && Client->Send(Bytes.GetData() + Total, Bytes.Num() - Total, Sent) && Sent > 0)
		{
			Total += Sent;
		}
	}
	CloseClient(Client);
	// Give the receive thread time to read everything and see the close before the server ticks: the
	// connection is already gone by the first tick, with all five messages still undispatched.
	FPlatformProcess::Sleep(0.3f);
	WaitFor([&]() {
		Server.Tick();
		return Got >= 5;
	},
		3.0);
	TestEqual(TEXT("all five delivered"), Got, 5);
	TestEqual(TEXT("and the connection removed"), Server.GetConnectionCount(), 0);
	Server.OnMessageReceived.Unbind();
	Server.StopListening();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingServerKeepsMapData, "Ramms.Streaming.Server.KeepsMapDataOnAFullQueue",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingServerKeepsMapData::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingTests;
	FRammsStreamServer Server(0, 4);
	Server.DefaultMaxInboundQueueSize = 4;
	if (!TestTrue(TEXT("server listens on a free port"), Server.StartListening()))
	{
		return false;
	}
	TArray<int32> Map;
	int32		  Frames = 0;
	int32		  Poses = 0;
	Server.OnMessageReceived.BindLambda([&](uint32, const FRammsStreamMessage& Msg) {
		if (Msg.Header.MessageType == ERammsStreamMessageType::MeshBlocks)
		{
			Map.Add(Msg.Payload.Num());
		}
		else if (Msg.Header.MessageType == ERammsStreamMessageType::MetadataOnly)
		{
			++Poses;
		}
		else
		{
			++Frames;
		}
	});
	FSocket* Client = ConnectClient(Server.GetPort(), 64 * 1024);
	if (!TestNotNull(TEXT("client connects"), Client))
	{
		Server.StopListening();
		return false;
	}
	TestTrue(TEXT("accepted"), WaitFor([&Server]() { return Server.GetConnectionCount() == 1; }, 3.0));
	// Three times the queue's room, map data and frames in turn, all before the server ticks.
	auto Send = [Client](const TSharedRef<FRammsStreamMessage>& Msg) {
		const TArray<uint8> Bytes = Msg->Serialize();
		int32				Total = 0, Sent = 0;
		while (Total < Bytes.Num() && Client->Send(Bytes.GetData() + Total, Bytes.Num() - Total, Sent) && Sent > 0)
		{
			Total += Sent;
		}
	};
	for (int32 i = 0; i < 12; ++i)
	{
		Send(MakeFrame(ERammsStreamMessageType::MeshBlocks, 200, 1000 + i));
		Send(MakeFrame(ERammsStreamMessageType::FrameRGB, 0, 64));
	}
	// The map's pose, sent once after it all, as ramms-map send --pose does.
	TSharedRef<FRammsStreamMessage> Pose = MakeFrame(ERammsStreamMessageType::MetadataOnly, 200, 0);
	Pose->SetMetadataString(TEXT("{\"type\":\"pose\"}"));
	Send(Pose);
	FPlatformProcess::Sleep(0.3f);
	WaitFor([&]() {
		Server.Tick();
		return Map.Num() >= 12 && Poses >= 1;
	},
		3.0);
	TestEqual(TEXT("every map message delivered"), Map.Num(), 12);
	TestEqual(TEXT("and the pose after them"), Poses, 1);
	bool bInOrder = true;
	for (int32 i = 0; i < Map.Num(); ++i)
	{
		bInOrder &= Map[i] == 1000 + i;
	}
	TestTrue(TEXT("in the order sent"), bInOrder);
	TestTrue(TEXT("frames dropped to make room"), Frames < 12);
	CloseClient(Client);
	Server.OnMessageReceived.Unbind();
	Server.StopListening();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingServerSlowClient, "Ramms.Streaming.Server.SlowClientDoesNotBlock",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingServerSlowClient::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingTests;
	// A send interrupted by StopListening is not an error, but say it if it happens.
	AddExpectedMessagePlain(TEXT("RMSS: Dropping connection"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);

	FRammsStreamServer Server(0, 4);
	if (!TestTrue(TEXT("server listens on a free port"), Server.StartListening()))
	{
		return false;
	}
	const uint16 Port = Server.GetPort();
	TestTrue(TEXT("the bound port is reported"), Port != 0);

	// Stalled subscribes but never reads a frame; Reader does.
	FSocket* Stalled = ConnectClient(Port, 8 * 1024);
	FSocket* Reader = ConnectClient(Port, 4 * 1024 * 1024);
	if (!TestNotNull(TEXT("stalled client connects"), Stalled) || !TestNotNull(TEXT("reading client connects"), Reader))
	{
		CloseClient(Stalled);
		CloseClient(Reader);
		Server.StopListening();
		return false;
	}
	TestTrue(TEXT("both clients accepted"), WaitFor([&Server]() { return Server.GetConnectionCount() == 2; }, 3.0));

	// Both subscribe to channel 1 (frames go only to clients that subscribed).
	TArray<uint8>			   ReaderBuffer, StalledBuffer;
	TArray<FRammsStreamHeader> Received, StalledReceived;
	TestTrue(TEXT("the stalled client subscribes"),
		Request(Server, *Stalled, ERammsStreamMessageType::Subscribe, TEXT("{\"channels\": [1]}"), StalledBuffer, StalledReceived));
	TestTrue(TEXT("the reading client subscribes"),
		Request(Server, *Reader, ERammsStreamMessageType::Subscribe, TEXT("{\"channels\": [1]}"), ReaderBuffer, Received));
	Received.Reset();

	// Far more than the stalled client's socket buffers hold. Nothing on the game thread may wait for it.
	constexpr int32 FrameBytes = 2 * 1024 * 1024;
	constexpr int32 Frames = 40;
	double			LongestCall = 0.0;
	for (int32 i = 0; i < Frames; ++i)
	{
		const TSharedRef<FRammsStreamMessage> Frame = MakeFrame(ERammsStreamMessageType::FrameRGB, 1, FrameBytes);
		Frame->Header.SequenceNum = static_cast<uint32>(i);

		double Start = FPlatformTime::Seconds();
		Server.BroadcastToSubscribers(Frame);
		LongestCall = FMath::Max(LongestCall, FPlatformTime::Seconds() - Start);

		Start = FPlatformTime::Seconds();
		Server.Tick();
		Server.GetConnectionCount();
		Server.HasSubscriber(1);
		LongestCall = FMath::Max(LongestCall, FPlatformTime::Seconds() - Start);

		DrainMessages(*Reader, ReaderBuffer, Received);
		FPlatformProcess::Sleep(0.005f);
	}
	TestTrue(FString::Printf(TEXT("broadcast / tick never wait on a client (longest call %.3f s)"), LongestCall), LongestCall < 0.25);

	// The reading client is served while the other is stalled.
	WaitFor([&]() {
		DrainMessages(*Reader, ReaderBuffer, Received);
		return Received.Num() > 0 && Received.Last().SequenceNum == static_cast<uint32>(Frames - 1);
	},
		5.0);
	TestTrue(FString::Printf(TEXT("the reading client received frames (%d)"), Received.Num()), Received.Num() >= 3);
	TestTrue(TEXT("and the latest one"), Received.Num() > 0 && Received.Last().SequenceNum == static_cast<uint32>(Frames - 1));
	bool bInOrder = true;
	for (int32 i = 1; i < Received.Num(); ++i)
	{
		bInOrder &= Received[i].SequenceNum > Received[i - 1].SequenceNum && Received[i].ChannelID == 1;
	}
	TestTrue(TEXT("whole frames, in order"), bInOrder);

	// Stopping does not wait on the stalled client either.
	const double StopStart = FPlatformTime::Seconds();
	Server.StopListening();
	const double StopSeconds = FPlatformTime::Seconds() - StopStart;
	TestTrue(FString::Printf(TEXT("StopListening is quick with a stalled client (%.3f s)"), StopSeconds), StopSeconds < 2.0);
	TestEqual(TEXT("no connection outlives StopListening"), Server.GetConnectionCount(), 0);

	CloseClient(Stalled);
	CloseClient(Reader);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingServerTakenPort, "Ramms.Streaming.Server.RefusesTakenPort",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingServerTakenPort::RunTest(const FString& Parameters)
{
	AddExpectedMessagePlain(TEXT("RMSS: "), ELogVerbosity::Error, EAutomationExpectedMessageFlags::Contains, 0);

	FRammsStreamServer First(0, 2);
	if (!TestTrue(TEXT("first server listens"), First.StartListening()))
	{
		return false;
	}
	FRammsStreamServer Second(First.GetPort(), 2);
	TestFalse(TEXT("a second server does not share the port"), Second.StartListening());
	TestFalse(TEXT("and says why"), Second.GetLastError().IsEmpty());
	TestFalse(TEXT("the second is not listening"), Second.IsListening());
	First.StopListening();
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingCameraFrames, "Ramms.Streaming.CameraFrames.Build",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingCameraFrames::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingTests;

	// 4x2 colour, 2x1 depth, 2x1 motion, 4x2 class mask.
	FCaptureData Data;
	Data.CameraID.ActorName = TEXT("Robot_C_0");
	Data.CameraID.ComponentName = TEXT("front");
	Data.CameraID.UniqueID = TEXT("Robot_C_0::front");
	Data.ActorPath = TEXT("/Temp/Map.Map:PersistentLevel.Robot_C_0");
	Data.Width = 4;
	Data.Height = 2;
	Data.ImageData.Init(FColor(10, 20, 30, 255), 8);
	Data.DepthWidth = 2;
	Data.DepthHeight = 1;
	Data.DepthData = { 150.0f, 250.0f };
	Data.MotionWidth = 2;
	Data.MotionHeight = 1;
	Data.MotionVectorData = { FVector2D(1.5, -2.0), FVector2D(0.25, 4.0) };
	Data.ClassWidth = 4;
	Data.ClassHeight = 2;
	Data.ClassData = { 0, 3, 3, 0, 7, 0, 0, 0 };

	FCameraCaptureSegTable Table;
	Table.FineNames[3] = FName(TEXT("Car"));
	Table.FineNames[7] = FName(TEXT("Bench"));

	constexpr int32 Base = 5;
	struct FExpect
	{
		ERammsCameraStreamRole	Role;
		int32					Channel;
		ERammsStreamMessageType Message;
		int32					W, H, Bytes;
		const TCHAR*			Fmt;
	};
	const FExpect Expected[] = {
		{ ERammsCameraStreamRole::Color, Base, ERammsStreamMessageType::FrameRGB, 4, 2, 4 * 2 * 4, TEXT("bgra8") },
		{ ERammsCameraStreamRole::Depth, Base + 100, ERammsStreamMessageType::FrameDepth, 2, 1, 2 * 4, TEXT("float32") },
		{ ERammsCameraStreamRole::Motion, Base + 200, ERammsStreamMessageType::FrameMotion, 2, 1, 2 * 8, TEXT("rg32f") },
		{ ERammsCameraStreamRole::Mask, Base + 300, ERammsStreamMessageType::FrameData, 4, 2, 4 * 2, TEXT("mono8") },
	};
	TSet<uint64> Keys;
	for (const FExpect& E : Expected)
	{
		const FString		 Role = FRammsCameraStreams::RoleName(E.Role);
		FRammsCameraFrameOut Frame;
		if (!TestTrue(Role + TEXT(": built"), FRammsCameraStreams::BuildFrame(Data, TEXT("front"), E.Role, Base, &Table, Frame)))
		{
			continue;
		}
		TestEqual(Role + TEXT(": channel"), Frame.Channel, E.Channel);
		TestTrue(Role + TEXT(": message type"), Frame.Message == E.Message);
		TestEqual(Role + TEXT(": width"), Frame.Width, E.W);
		TestEqual(Role + TEXT(": height"), Frame.Height, E.H);
		TestEqual(Role + TEXT(": payload bytes"), Frame.Payload.Num(), E.Bytes);

		// The stream key: the same one the frame's own metadata gives, and one per role.
		TestTrue(Role + TEXT(": has a stream key"), Frame.StreamKey != 0);
		TestTrue(Role + TEXT(": the key its metadata gives"), URammsStreamingSubsystem::StreamKeyFromMetadata(Frame.MetadataJson) == Frame.StreamKey);
		Keys.Add(Frame.StreamKey);

		const TSharedPtr<FJsonObject> Meta = ParseJson(Frame.MetadataJson);
		if (!TestTrue(Role + TEXT(": metadata is JSON"), Meta.IsValid()))
		{
			continue;
		}
		TestEqual(Role + TEXT(": w is the payload grid"), static_cast<int32>(Meta->GetNumberField(TEXT("w"))), E.W);
		TestEqual(Role + TEXT(": h is the payload grid"), static_cast<int32>(Meta->GetNumberField(TEXT("h"))), E.H);
		TestEqual(Role + TEXT(": fmt"), Meta->GetStringField(TEXT("fmt")), FString(E.Fmt));
		TestEqual(Role + TEXT(": actor is the owner's path"), Meta->GetStringField(TEXT("actor")), Data.ActorPath);
		TestEqual(Role + TEXT(": stream_id"), Meta->GetStringField(TEXT("stream_id")), FRammsCameraStreams::StreamId(TEXT("front"), E.Role));
		TestEqual(Role + TEXT(": group"), Meta->GetStringField(TEXT("group")), FString(TEXT("front")));
	}
	TestEqual(TEXT("four roles, four stream keys"), Keys.Num(), 4);

	// Another camera's colour on the same channel is another stream.
	FCaptureData Other = Data;
	Other.CameraID.ComponentName = TEXT("rear");
	Other.CameraID.UniqueID = TEXT("Robot_C_0::rear");
	FRammsCameraFrameOut FrontColor, RearColor;
	if (FRammsCameraStreams::BuildFrame(Data, TEXT("front"), ERammsCameraStreamRole::Color, Base, nullptr, FrontColor)
		&& FRammsCameraStreams::BuildFrame(Other, TEXT("rear"), ERammsCameraStreamRole::Color, Base, nullptr, RearColor))
	{
		TestTrue(TEXT("two cameras on one channel: two stream keys"), FrontColor.Channel == RearColor.Channel && FrontColor.StreamKey != RearColor.StreamKey);
	}
	TestTrue(TEXT("no metadata, no stream key"), URammsStreamingSubsystem::StreamKeyFromMetadata(FString()) == 0);
	TestTrue(TEXT("metadata without an identity, no stream key"), URammsStreamingSubsystem::StreamKeyFromMetadata(TEXT("{\"w\": 4}")) == 0);

	// The payloads hold the planes, in the wire formats.
	FRammsCameraFrameOut Motion;
	if (FRammsCameraStreams::BuildFrame(Data, TEXT("front"), ERammsCameraStreamRole::Motion, Base, nullptr, Motion) && Motion.Payload.Num() == 16)
	{
		const float* V = reinterpret_cast<const float*>(Motion.Payload.GetData());
		TestTrue(TEXT("motion: interleaved float32 x, y"), V[0] == 1.5f && V[1] == -2.0f && V[2] == 0.25f && V[3] == 4.0f);
	}
	FRammsCameraFrameOut Depth;
	if (FRammsCameraStreams::BuildFrame(Data, TEXT("front"), ERammsCameraStreamRole::Depth, Base, nullptr, Depth) && Depth.Payload.Num() == 8)
	{
		const float* D = reinterpret_cast<const float*>(Depth.Payload.GetData());
		TestTrue(TEXT("depth: float32 cm"), D[0] == 150.0f && D[1] == 250.0f);
		const TSharedPtr<FJsonObject> Meta = ParseJson(Depth.MetadataJson);
		TestTrue(TEXT("depth: unit cm"), Meta.IsValid() && Meta->GetStringField(TEXT("unit")) == TEXT("cm"));
	}
	FRammsCameraFrameOut Color;
	if (FRammsCameraStreams::BuildFrame(Data, TEXT("front"), ERammsCameraStreamRole::Color, Base, nullptr, Color) && Color.Payload.Num() == 32)
	{
		TestTrue(TEXT("colour: B, G, R, A bytes"), Color.Payload[0] == 30 && Color.Payload[1] == 20 && Color.Payload[2] == 10 && Color.Payload[3] == 255);
	}
	FRammsCameraFrameOut Mask;
	if (FRammsCameraStreams::BuildFrame(Data, TEXT("front"), ERammsCameraStreamRole::Mask, Base, &Table, Mask))
	{
		TestTrue(TEXT("mask: the class values"), Mask.Payload == Data.ClassData);
		const TSharedPtr<FJsonObject>  Meta = ParseJson(Mask.MetadataJson);
		const TSharedPtr<FJsonObject>* Classes = nullptr;
		TestTrue(TEXT("mask: the class table"), Meta.IsValid() && Meta->TryGetObjectField(TEXT("classes"), Classes) && Classes && (*Classes)->GetStringField(TEXT("3")) == TEXT("Car"));
		TestTrue(TEXT("mask: NumSegmentIDs from the table"), Meta.IsValid() && static_cast<int32>(Meta->GetObjectField(TEXT("MaterialScalarParameters"))->GetNumberField(TEXT("NumSegmentIDs"))) == 8);
	}

	// A reserved stencil value (something else's custom depth, RammsUI's projector surfaces say) shows up in the mask:
	// NumSegmentIDs covers it and the metadata lists it.
	Table.Reserved.Add(200);
	TestEqual(TEXT("NumSegmentIds covers a reserved value"), FRammsCameraStreams::NumSegmentIds(Table), 201);
	FCaptureData WithReserved = Data;
	WithReserved.ClassData[6] = 200;
	FRammsCameraFrameOut ReservedMask;
	if (TestTrue(TEXT("mask with a reserved value built"), FRammsCameraStreams::BuildFrame(WithReserved, TEXT("front"), ERammsCameraStreamRole::Mask, Base, &Table, ReservedMask)))
	{
		const TSharedPtr<FJsonObject> Meta = ParseJson(ReservedMask.MetadataJson);
		TestTrue(TEXT("NumSegmentIDs above every mask value"),
			Meta.IsValid() && static_cast<int32>(Meta->GetObjectField(TEXT("MaterialScalarParameters"))->GetNumberField(TEXT("NumSegmentIDs"))) == 201);
		const TArray<TSharedPtr<FJsonValue>>* Reserved = nullptr;
		TestTrue(TEXT("reserved values listed"), Meta.IsValid() && Meta->TryGetArrayField(TEXT("reserved"), Reserved) && Reserved && Reserved->Num() == 1 && static_cast<int32>((*Reserved)[0]->AsNumber()) == 200);
	}
	// A value neither the table nor its reserved values know is still below NumSegmentIDs.
	FCaptureData Stray = Data;
	Stray.ClassData[6] = 250;
	FRammsCameraFrameOut StrayMask;
	if (FRammsCameraStreams::BuildFrame(Stray, TEXT("front"), ERammsCameraStreamRole::Mask, Base, &Table, StrayMask))
	{
		const TSharedPtr<FJsonObject> Meta = ParseJson(StrayMask.MetadataJson);
		TestTrue(TEXT("NumSegmentIDs covers a stray value"),
			Meta.IsValid() && static_cast<int32>(Meta->GetObjectField(TEXT("MaterialScalarParameters"))->GetNumberField(TEXT("NumSegmentIDs"))) == 251);
	}

	// Planes the capture did not produce are not built; nor a role whose channel would not fit the header.
	FCaptureData		 Bare;
	FRammsCameraFrameOut Unused;
	TestFalse(TEXT("no motion plane: no motion frame"), FRammsCameraStreams::BuildFrame(Bare, TEXT("x"), ERammsCameraStreamRole::Motion, 0, nullptr, Unused));
	TestFalse(TEXT("no mask: no mask frame"), FRammsCameraStreams::BuildFrame(Bare, TEXT("x"), ERammsCameraStreamRole::Mask, 0, nullptr, Unused));
	TestFalse(TEXT("mask channel past 65535"), FRammsCameraStreams::BuildFrame(Data, TEXT("x"), ERammsCameraStreamRole::Mask, 65300, nullptr, Unused));
	TestTrue(TEXT("colour on 65300 still fits"), FRammsCameraStreams::BuildFrame(Data, TEXT("x"), ERammsCameraStreamRole::Color, 65300, nullptr, Unused));
	TestTrue(TEXT("base channel range"), FRammsCameraStreams::IsValidBaseChannel(65235) && !FRammsCameraStreams::IsValidBaseChannel(65236) && !FRammsCameraStreams::IsValidBaseChannel(-1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingSourceStreamName, "Ramms.Streaming.Source.StreamName",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingSourceStreamName::RunTest(const FString& Parameters)
{
	URammsStreamSourceComponent* Source = NewObject<URammsStreamSourceComponent>();
	FCameraIdentifier			 Camera;
	Camera.ActorName = TEXT("Robot_C_0");
	Camera.ComponentName = TEXT("front_wide");
	Camera.UniqueID = TEXT("Robot_C_0::front_wide");

	Source->StreamName = TEXT("front");
	Source->CameraFilter = TEXT("front");
	Source->bExactCameraFilter = false;
	TestEqual(TEXT("a substring filter (several cameras) streams under the component name"), Source->GetStreamNameFor(Camera), FString(TEXT("front_wide")));
	Source->bExactCameraFilter = true;
	TestEqual(TEXT("an exact filter (one camera) streams under StreamName"), Source->GetStreamNameFor(Camera), FString(TEXT("front")));
	Source->StreamName.Reset();
	TestEqual(TEXT("no StreamName: the component name"), Source->GetStreamNameFor(Camera), FString(TEXT("front_wide")));
	return true;
}

/** The sink's frame queue and tick, for the tests below (a sink outside a world gets no ticks of its own). */
struct FRammsStreamSinkTestAccess
{
	static void Queue(URammsStreamSinkComponent& Sink, const FRammsStreamMessage& Msg) { Sink.QueueFrame(Msg); }
	static void Process(URammsStreamSinkComponent& Sink) { Sink.ProcessPendingFrames(); }
	static bool Busy(const URammsStreamSinkComponent& Sink) { return Sink.DecodingChannels.Num() > 0 || Sink.WaitingCompressed.Num() > 0; }
};

namespace RammsStreamingDecodeTests
{
	IImageWrapperModule& ImageWrapper()
	{
		return FModuleManager::LoadModuleChecked<IImageWrapperModule>(FName(TEXT("ImageWrapper")));
	}

	/** A Width x Height image of one colour, compressed as Format. */
	TArray<uint8> Encode(EImageFormat Format, int32 Width, int32 Height, FColor Color)
	{
		TArray<FColor> Pixels;
		Pixels.Init(Color, Width * Height);
		const TSharedPtr<IImageWrapper> Wrapper = ImageWrapper().CreateImageWrapper(Format);
		Wrapper->SetRaw(Pixels.GetData(), Pixels.Num() * sizeof(FColor), Width, Height, ERGBFormat::BGRA, 8);
		const TArray64<uint8> Compressed = Wrapper->GetCompressed(Format == EImageFormat::JPEG ? 95 : 0);
		return TArray<uint8>(Compressed.GetData(), static_cast<int32>(Compressed.Num()));
	}

	FRammsStreamMessage ImageFrame(uint16 Channel, const TArray<uint8>& Payload, const FString& Metadata,
		ERammsStreamCompression Flag = ERammsStreamCompression::None)
	{
		FRammsStreamMessage Msg;
		Msg.Header.MessageType = ERammsStreamMessageType::ImageData;
		Msg.Header.ChannelID = Channel;
		Msg.Header.SetCompression(Flag);
		Msg.Payload = Payload;
		Msg.Header.PayloadLen = static_cast<uint32>(Payload.Num());
		Msg.SetMetadataString(Metadata);
		return Msg;
	}

	/** The colour at the middle of a channel's latest BGRA8 frame (black when it has none). */
	FColor Middle(const URammsStreamSinkComponent& Sink, int32 Channel, int32 Width, int32 Height)
	{
		TArray<uint8> Raw;
		if (!Sink.GetLatestRawData(Channel, Raw) || Raw.Num() != Width * Height * 4)
		{
			return FColor(0, 0, 0, 0);
		}
		const int32 At = ((Height / 2) * Width + Width / 2) * 4;
		return FColor(Raw[At + 2], Raw[At + 1], Raw[At + 0], Raw[At + 3]);
	}

	bool Near(const FColor& A, const FColor& B, int32 Tolerance)
	{
		return FMath::Abs(A.R - B.R) <= Tolerance && FMath::Abs(A.G - B.G) <= Tolerance && FMath::Abs(A.B - B.B) <= Tolerance
			&& A.A == B.A;
	}

	/** Ticks the sink until its decodes have all landed, or 10 s pass. */
	bool Settle(URammsStreamSinkComponent& Sink)
	{
		const double Deadline = FPlatformTime::Seconds() + 10.0;
		do
		{
			FRammsStreamSinkTestAccess::Process(Sink);
			if (!FRammsStreamSinkTestAccess::Busy(Sink))
			{
				return true;
			}
			FPlatformProcess::Sleep(0.005f);
		}
		while (FPlatformTime::Seconds() < Deadline);
		return false;
	}
} // namespace RammsStreamingDecodeTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingDecodeImages, "Ramms.Streaming.Sink.DecodeJpegAndPng",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingDecodeImages::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingDecodeTests;

	// JPEG: a flat colour survives within a few levels, in B, G, R, A order, alpha opaque.
	const TArray<uint8> Jpeg = Encode(EImageFormat::JPEG, 64, 40, FColor(250, 20, 10));
	TArray<uint8>		Pixels;
	int32				Width = 0, Height = 0;
	FString				Error;
	TestTrue(TEXT("a JPEG decodes"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), Jpeg.GetData(), Jpeg.Num(), Pixels, Width, Height, Error));
	TestEqual(TEXT("its width"), Width, 64);
	TestEqual(TEXT("its height"), Height, 40);
	TestEqual(TEXT("BGRA8, packed"), Pixels.Num(), 64 * 40 * 4);
	if (Pixels.Num() == 64 * 40 * 4)
	{
		const int32 At = (20 * 64 + 32) * 4;
		TestTrue(TEXT("red where it was red"), Near(FColor(Pixels[At + 2], Pixels[At + 1], Pixels[At], Pixels[At + 3]), FColor(250, 20, 10, 255), 8));
	}

	// PNG: exact.
	const TArray<uint8> Png = Encode(EImageFormat::PNG, 3, 2, FColor(1, 2, 3, 255));
	TestTrue(TEXT("a PNG decodes"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), Png.GetData(), Png.Num(), Pixels, Width, Height, Error));
	TestTrue(TEXT("exactly"), Width == 3 && Height == 2 && Pixels.Num() == 24 && Pixels[0] == 3 && Pixels[1] == 2 && Pixels[2] == 1 && Pixels[3] == 255);

	// Anything else is refused, and says why.
	const uint8 Junk[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	TestFalse(TEXT("junk is not an image"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), Junk, sizeof(Junk), Pixels, Width, Height, Error));
	TestTrue(TEXT("and the error says so"), Error.Contains(TEXT("not a JPEG or PNG")));
	TestFalse(TEXT("nothing is not an image"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), nullptr, 0, Pixels, Width, Height, Error));

	// An image whose header claims more pixels than the sink decodes is refused before decoding: a PNG of
	// one flat colour compresses a 16-megapixel-plus frame into a few kilobytes.
	const TArray<uint8> Huge = Encode(EImageFormat::PNG, 4097, 4096, FColor(0, 0, 0));
	TestTrue(TEXT("the oversized PNG is small"), Huge.Num() < 1024 * 1024);
	TestFalse(TEXT("an oversized image is refused"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), Huge.GetData(), Huge.Num(), Pixels, Width, Height, Error));
	TestTrue(TEXT("and says why"), Error.Contains(TEXT("larger than the sink decodes")));
	const TArray<uint8> Tall = Encode(EImageFormat::PNG, 2, 8193, FColor(0, 0, 0));
	TestFalse(TEXT("so is one too tall"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), Tall.GetData(), Tall.Num(), Pixels, Width, Height, Error));
	const TArray<uint8> Fisheye = Encode(EImageFormat::JPEG, 1920, 1200, FColor(40, 50, 60));
	TestTrue(TEXT("a full-sensor fisheye frame is not"), RammsStreamImage::DecodeToBGRA8(ImageWrapper(), Fisheye.GetData(), Fisheye.Num(), Pixels, Width, Height, Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingImageCompression, "Ramms.Streaming.Sink.CompressionFromHeaderOrFmt",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingImageCompression::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingDecodeTests;
	const TArray<uint8> None;
	TestEqual(TEXT("raw pixels"), RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}")), TEXT("bgr8")), ERammsStreamCompression::None);
	TestEqual(TEXT("the JPEG flag"), RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}"), ERammsStreamCompression::JPEG), TEXT("bgra8")),
		ERammsStreamCompression::JPEG);
	TestEqual(TEXT("the PNG flag"), RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}"), ERammsStreamCompression::PNG), TEXT("")),
		ERammsStreamCompression::PNG);
	TestEqual(TEXT("fmt jpeg"), RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}")), TEXT("jpeg")), ERammsStreamCompression::JPEG);
	TestEqual(TEXT("fmt jpg"), RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}")), TEXT("jpg")), ERammsStreamCompression::JPEG);
	TestEqual(TEXT("fmt png"), RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}")), TEXT("png")), ERammsStreamCompression::PNG);
	TestEqual(TEXT("the LZ4 flag is reported, not taken for an image"),
		RammsStreamImage::GetImageCompression(ImageFrame(0, None, TEXT("{}"), ERammsStreamCompression::LZ4), TEXT("bgra8")), ERammsStreamCompression::LZ4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingSinkCompressedFrames, "Ramms.Streaming.Sink.CompressedFramesBecomeTextures",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingSinkCompressedFrames::RunTest(const FString& Parameters)
{
	using namespace RammsStreamingDecodeTests;
	URammsStreamSinkComponent* Sink = NewObject<URammsStreamSinkComponent>(GetTransientPackage());

	// A JPEG flagged in the header, as ramms_tools' send_image(compression=JPEG) sends it: decoded off the
	// game thread, then the channel's BGRA8 texture at the image's size.
	const FString FisheyeMeta = TEXT("{\"w\":64,\"h\":40,\"fmt\":\"jpeg\",\"stream_id\":\"camera/fisheye_front_left/color\",")
								TEXT("\"intrinsics\":{\"fx\":24.2,\"fy\":24.2,\"cx\":31.5,\"cy\":19.5,\"distortion_model\":\"equidistant\",\"d\":[0.03,-0.03,0.003,0]}}");
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(10, Encode(EImageFormat::JPEG, 64, 40, FColor(250, 20, 10)), FisheyeMeta, ERammsStreamCompression::JPEG));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestTrue(TEXT("the decode lands"), Settle(*Sink));
	UTexture2D* Texture = Sink->GetLatestTexture(10);
	TestTrue(TEXT("a texture of the image's size"), Texture && Texture->GetSizeX() == 64 && Texture->GetSizeY() == 40);
	TestEqual(TEXT("in BGRA8"), Sink->GetLatestPixelFormat(10), PF_B8G8R8A8);
	TestTrue(TEXT("with the image's pixels"), Near(Middle(*Sink, 10, 64, 40), FColor(250, 20, 10, 255), 8));

	// A PNG named only by its fmt, with no w/h at all.
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(11, Encode(EImageFormat::PNG, 8, 6, FColor(5, 200, 90)), TEXT("{\"fmt\":\"png\"}")));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestTrue(TEXT("the PNG lands"), Settle(*Sink));
	TestTrue(TEXT("its own size, exactly"), Middle(*Sink, 11, 8, 6) == FColor(5, 200, 90, 255));

	// Frames that arrive while a channel decodes: the newest one wins, and the channel ends on it.
	const FColor Colors[] = { FColor(0, 255, 0), FColor(0, 0, 255), FColor(255, 255, 255), FColor(255, 0, 255) };
	for (const FColor& Color : Colors)
	{
		FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(10, Encode(EImageFormat::JPEG, 64, 40, Color), FisheyeMeta, ERammsStreamCompression::JPEG));
		FRammsStreamSinkTestAccess::Process(*Sink);
	}
	TestTrue(TEXT("the burst lands"), Settle(*Sink));
	TestTrue(TEXT("on the newest frame"), Near(Middle(*Sink, 10, 64, 40), FColor(255, 0, 255, 255), 8));

	// A raw frame on another channel is untouched by any of it: a texture on the same tick.
	TArray<uint8> Bgra;
	Bgra.Init(77, 4 * 4 * 4);
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(0, Bgra, TEXT("{\"w\":4,\"h\":4,\"fmt\":\"bgra8\"}")));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestTrue(TEXT("raw frames still go straight through"), Middle(*Sink, 0, 4, 4) == FColor(77, 77, 77, 77));

	// A raw frame that arrives while an older JPEG decodes on its channel stays: the decode, older, is dropped.
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(10, Encode(EImageFormat::JPEG, 64, 40, FColor(0, 255, 0)), FisheyeMeta, ERammsStreamCompression::JPEG));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TArray<uint8> Grey;
	Grey.Init(128, 64 * 40 * 4);
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(10, Grey, TEXT("{\"w\":64,\"h\":40,\"fmt\":\"bgra8\"}")));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestTrue(TEXT("the overtaken decode lands"), Settle(*Sink));
	TestTrue(TEXT("and the newer raw frame stays"), Middle(*Sink, 10, 64, 40) == FColor(128, 128, 128, 128));

	// A FrameData (or depth) frame on the same channel is another stream, not a newer colour frame: the
	// JPEG decoding when it arrives is still delivered after it.
	// Both queued before one Process: the JPEG is sent off to decode, then the FrameData frame is shown, and
	// the decoded JPEG can only land on a later tick -- so the order is fixed, not up to the decode's speed.
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(10, Encode(EImageFormat::JPEG, 64, 40, FColor(0, 0, 255)), FisheyeMeta, ERammsStreamCompression::JPEG));
	FRammsStreamMessage Mono = ImageFrame(10, TArray<uint8>(), TEXT("{\"w\":64,\"h\":40,\"fmt\":\"mono8\"}"));
	Mono.Header.MessageType = ERammsStreamMessageType::FrameData;
	Mono.Payload.Init(200, 64 * 40);
	Mono.Header.PayloadLen = 64 * 40;
	FRammsStreamSinkTestAccess::Queue(*Sink, Mono);
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestEqual(TEXT("the FrameData frame is shown first"), Sink->GetLatestPixelFormat(10), PF_G8);
	TestTrue(TEXT("the decode lands"), Settle(*Sink));
	TestEqual(TEXT("and is delivered: the channel's latest frame is the JPEG's BGRA8"), Sink->GetLatestPixelFormat(10), PF_B8G8R8A8);
	TestTrue(TEXT("with its pixels"), Near(Middle(*Sink, 10, 64, 40), FColor(0, 0, 255, 255), 8));

	// A flagged image needs no metadata at all.
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(12, Encode(EImageFormat::PNG, 5, 4, FColor(9, 8, 7)), TEXT(""), ERammsStreamCompression::PNG));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestTrue(TEXT("the bare PNG lands"), Settle(*Sink));
	TestTrue(TEXT("at its own size"), Middle(*Sink, 12, 5, 4) == FColor(9, 8, 7, 255));

	// A channel dropped from ListenChannels while it decodes gets nothing more.
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(13, Encode(EImageFormat::PNG, 5, 4, FColor(1, 1, 1)), TEXT("{\"fmt\":\"png\"}")));
	FRammsStreamSinkTestAccess::Process(*Sink);
	Sink->ListenChannels = { 10 };
	TestTrue(TEXT("the dropped channel's decode lands"), Settle(*Sink));
	TestTrue(TEXT("and is not shown"), Sink->GetLatestTexture(13) == nullptr);
	Sink->ListenChannels.Reset();

	// A broken JPEG leaves the channel's last good frame and frees it for the next.
	AddExpectedError(TEXT("Compressed IMAGE_DATA on channel 10 not shown"), EAutomationExpectedErrorFlags::Contains, 1);
	FRammsStreamSinkTestAccess::Queue(*Sink, ImageFrame(10, TArray<uint8>({ 0xFF, 0xD8, 0xFF, 0x00 }), FisheyeMeta, ERammsStreamCompression::JPEG));
	FRammsStreamSinkTestAccess::Process(*Sink);
	TestTrue(TEXT("the failure lands too"), Settle(*Sink));
	TestTrue(TEXT("the last good frame stays"), Near(Middle(*Sink, 10, 64, 40), FColor(0, 0, 255, 255), 8));
	return true;
}

// --- MESH_BLOCKS ---------------------------------------------------------------------------------

namespace
{
	// ramms-tools' tests/fixtures/mesh_blocks_golden.bin: the same bytes are tested on both sides.
	// Blocks of 0.4 m: (0,0,0) a quad at z = 0.1, (-1,2,0) one triangle, (3,-4,1) removed.
	const uint8 GMeshBlocksGolden[] = {
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x02, 0x00, 0x00, 0x50, 0x00, 0x50, 0x00, 0x60,
		0xFF, 0xAF, 0x00, 0x50, 0x00, 0x60, 0xFF, 0xAF, 0xFF, 0xAF, 0x00, 0x60, 0x00, 0x50, 0xFF, 0xAF,
		0x00, 0x60, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02, 0x00,
		0x03, 0x00, 0xFF, 0xFF, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x60, 0x00, 0x50,
		0x66, 0x46, 0xFF, 0x9F, 0x00, 0x50, 0x66, 0x46, 0xFF, 0x7F, 0x00, 0x70, 0xFF, 0x9F, 0x0A, 0x14,
		0x1E, 0x28, 0x32, 0x3C, 0x46, 0x50, 0x5A, 0x7F, 0x00, 0x00, 0x81, 0x7F, 0x7F, 0x00, 0x00, 0x01,
		0x00, 0x02, 0x00, 0x03, 0x00, 0xFC, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00};

	FRammsStreamMessage MakeMeshBlocksMessage(TConstArrayView<uint8> Payload, const FString& Metadata)
	{
		FRammsStreamMessage Message;
		Message.Header.MessageType = ERammsStreamMessageType::MeshBlocks;
		Message.Header.ChannelID = RammsMeshBlocks::DefaultChannel;
		Message.SetMetadataString(Metadata);
		Message.Payload = TArray<uint8>(Payload.GetData(), Payload.Num());
		return Message;
	}

	const TCHAR* GMeshBlocksMetadata = TEXT("{\"format\":\"mesh_blocks_v1\",\"layer\":\"mesh\",\"frame\":\"odom\","
		"\"units\":\"m\",\"block_size\":0.4,\"voxel_size\":0.05,\"epoch\":7,\"clear\":true,\"blocks\":3,"
		"\"part\":1,\"parts\":1,\"source\":\"test\"}");

	bool NearVec(const FVector3f& A, const FVector3f& B, float Tolerance)
	{
		return A.Equals(B, Tolerance);
	}
} // namespace

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingMeshBlocksGolden, "Ramms.Streaming.MeshBlocks.Golden",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingMeshBlocksGolden::RunTest(const FString& Parameters)
{
	TestEqual(TEXT("MeshBlocks is 0x07"), static_cast<uint8>(ERammsStreamMessageType::MeshBlocks), uint8(0x07));
	TestTrue(TEXT("MeshBlocks is data"), GetFrameCategory(ERammsStreamMessageType::MeshBlocks) == ERammsFrameCategory::Data);

	const FRammsStreamMessage Message = MakeMeshBlocksMessage(GMeshBlocksGolden, GMeshBlocksMetadata);
	FRammsMeshBlocksInfo	  Info;
	TArray<FRammsMeshBlock>	  Blocks;
	FString					  Error;
	if (!TestTrue(TEXT("decodes"), RammsMeshBlocks::Decode(Message, Info, Blocks, Error)))
	{
		AddError(Error);
		return false;
	}
	TestEqual(TEXT("frame"), Info.Frame, FString(TEXT("odom")));
	TestEqual(TEXT("block size"), Info.BlockSize, 0.4);
	TestEqual(TEXT("voxel size"), Info.VoxelSize, 0.05);
	TestTrue(TEXT("epoch"), Info.Epoch == 7);
	TestTrue(TEXT("clear"), Info.bClear);
	TestEqual(TEXT("source"), Info.Source, FString(TEXT("test")));
	if (!TestEqual(TEXT("three blocks"), Blocks.Num(), 3))
	{
		return false;
	}

	// The quad: corners (0.05, 0.05), (0.35, 0.05), (0.35, 0.35), (0.05, 0.35) at z = 0.1.
	const FRammsMeshBlock& Quad = Blocks[0];
	const float			   Step = 0.8f / 65535.0f; // one quantum, 2 x block size / 65535
	TestTrue(TEXT("quad index"), Quad.Index == FIntVector(0, 0, 0));
	TestEqual(TEXT("quad vertices"), Quad.Positions.Num(), 4);
	TestTrue(TEXT("quad v0"), NearVec(Quad.Positions[0], FVector3f(0.05f, 0.05f, 0.1f), Step));
	TestTrue(TEXT("quad v2"), NearVec(Quad.Positions[2], FVector3f(0.35f, 0.35f, 0.1f), Step));
	TestEqual(TEXT("quad colour 0"), Quad.Colors[0], FColor(255, 0, 0, 255));
	TestEqual(TEXT("quad colour 3"), Quad.Colors[3], FColor(255, 255, 255, 255));
	TestTrue(TEXT("quad normal"), NearVec(Quad.Normals[1], FVector3f(0, 0, 1), 1e-3f));
	TestTrue(TEXT("quad triangles"), Quad.Triangles == TArray<uint16>({ 0, 1, 2, 0, 2, 3 }));

	// The triangle in block (-1, 2, 0): a negative index puts it at x < 0.
	const FRammsMeshBlock& Tri = Blocks[1];
	TestTrue(TEXT("triangle index"), Tri.Index == FIntVector(-1, 2, 0));
	TestTrue(TEXT("triangle v0"), NearVec(Tri.Positions[0], FVector3f(-0.3f, 0.85f, 0.02f), Step));
	TestTrue(TEXT("triangle v2"), NearVec(Tri.Positions[2], FVector3f(-0.2f, 0.95f, 0.3f), Step));
	TestEqual(TEXT("triangle colour 1"), Tri.Colors[1], FColor(40, 50, 60, 255));
	TestTrue(TEXT("normal +x"), NearVec(Tri.Normals[0], FVector3f(1, 0, 0), 1e-3f));
	TestTrue(TEXT("normal -y"), NearVec(Tri.Normals[1], FVector3f(0, -1, 0), 1e-3f));
	TestTrue(TEXT("normal -z"), NearVec(Tri.Normals[2], FVector3f(0, 0, -1), 1e-3f));
	TestTrue(TEXT("triangle"), Tri.Triangles == TArray<uint16>({ 0, 1, 2 }));

	TestTrue(TEXT("removal index"), Blocks[2].Index == FIntVector(3, -4, 1));
	TestTrue(TEXT("removal"), Blocks[2].IsRemoval());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingMeshBlocksRefusals, "Ramms.Streaming.MeshBlocks.Refusals",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingMeshBlocksRefusals::RunTest(const FString& Parameters)
{
	const TConstArrayView<uint8> Golden(GMeshBlocksGolden);
	TArray<FRammsMeshBlock>		 Blocks;
	FString						 Error;

	TestFalse(TEXT("cut short"), RammsMeshBlocks::DecodePayload(Golden.Left(Golden.Num() - 11), 0.4, 3, Blocks, Error));
	TestFalse(TEXT("one block missing"), RammsMeshBlocks::DecodePayload(Golden.Left(Golden.Num() - 10), 0.4, 3, Blocks, Error));
	TestTrue(TEXT("count unchecked"), RammsMeshBlocks::DecodePayload(Golden.Left(Golden.Num() - 10), 0.4, -1, Blocks, Error));
	TestEqual(TEXT("two blocks without the removal"), Blocks.Num(), 2);

	TArray<uint8> Extra(Golden.GetData(), Golden.Num());
	Extra.Add(0);
	TestFalse(TEXT("bytes left over"), RammsMeshBlocks::DecodePayload(Extra, 0.4, 3, Blocks, Error));

	TArray<uint8> BadIndex(Golden.GetData(), Golden.Num());
	BadIndex[10 + 4 * 11 + 6] = 9; // the quad's second triangle's first index -> vertex 9 of 4
	TestFalse(TEXT("index out of range"), RammsMeshBlocks::DecodePayload(BadIndex, 0.4, 3, Blocks, Error));

	TArray<uint8> BadRemoval(Golden.GetData(), Golden.Num());
	BadRemoval[Golden.Num() - 2] = 1; // the removal's triangle count: a record with t = 1 and n = 0
	TestFalse(TEXT("triangles without vertices"), RammsMeshBlocks::DecodePayload(BadRemoval, 0.4, 3, Blocks, Error));

	FRammsMeshBlocksInfo Info;
	TestFalse(TEXT("no block size"),
		RammsMeshBlocks::ParseInfo(MakeMeshBlocksMessage(Golden, TEXT("{\"format\":\"mesh_blocks_v1\",\"blocks\":3}")), Info, Error));
	TestFalse(TEXT("other format"),
		RammsMeshBlocks::ParseInfo(MakeMeshBlocksMessage(Golden, TEXT("{\"format\":\"mesh_blocks_v9\",\"block_size\":0.4}")), Info, Error));

	FRammsStreamMessage Compressed = MakeMeshBlocksMessage(Golden, GMeshBlocksMetadata);
	Compressed.Header.SetCompression(ERammsStreamCompression::LZ4);
	TestFalse(TEXT("compressed"), RammsMeshBlocks::ParseInfo(Compressed, Info, Error));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRammsStreamingMeshBlocksPose, "Ramms.Streaming.MeshBlocks.Pose",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FRammsStreamingMeshBlocksPose::RunTest(const FString& Parameters)
{
	FRammsStreamMessage Message;
	Message.Header.MessageType = ERammsStreamMessageType::MetadataOnly;
	Message.SetMetadataString(TEXT("{\"type\":\"pose\",\"layer\":\"mesh\",\"frame\":\"odom\",\"child_frame\":\"base_link\","
		"\"position\":[1.5,-2,0.25],\"orientation\":[0,0,0.7071068,0.7071068]}"));
	FRammsMapPose Pose;
	if (!TestTrue(TEXT("parses"), RammsMeshBlocks::ParsePose(Message, Pose)))
	{
		return false;
	}
	TestEqual(TEXT("child frame"), Pose.ChildFrame, FString(TEXT("base_link")));
	TestTrue(TEXT("position"), Pose.Position.Equals(FVector3d(1.5, -2.0, 0.25), 1e-9));
	TestTrue(TEXT("yaw 90"), Pose.Orientation.RotateVector(FVector3d::ForwardVector).Equals(FVector3d(0, 1, 0), 1e-6));

	Message.SetMetadataString(TEXT("{\"type\":\"stats\"}"));
	TestFalse(TEXT("not a pose"), RammsMeshBlocks::ParsePose(Message, Pose));
	Message.SetMetadataString(TEXT("{\"type\":\"pose\",\"position\":[1,null,0],\"orientation\":[0,0,0,1]}"));
	TestFalse(TEXT("a null component"), RammsMeshBlocks::ParsePose(Message, Pose));
	Message.SetMetadataString(TEXT("{\"type\":\"pose\",\"position\":[1,\"2\",0],\"orientation\":[0,0,0,1]}"));
	TestFalse(TEXT("a string component"), RammsMeshBlocks::ParsePose(Message, Pose));
	Message.SetMetadataString(TEXT("{\"type\":\"pose\",\"position\":[1,2,0],\"orientation\":[0,0,0,0]}"));
	TestFalse(TEXT("no rotation"), RammsMeshBlocks::ParsePose(Message, Pose));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
