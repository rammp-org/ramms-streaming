# RammsStreaming

Bidirectional TCP-based binary streaming plugin for real-time sensor data in the
**RAMMP** robotics project. Built on Unreal Engine 5.7, it uses a custom **RMSS**
(Ramms Stream) protocol to push and pull frames — RGB, depth, RGBD, motion vectors,
point clouds, and generic image data — between UE and external applications.

**Plugin dependency:** [CameraCapture](../CameraCapture/)

---

## Architecture

```mermaid
flowchart TB
    subgraph Subsystem["URammsStreamingSubsystem<br/>(GameInstance — persists across levels)"]
        Server["FRammsStreamServer<br/>(FRunnable — accept + send thread)"]
        Broadcast["BroadcastRGBFrame / DepthFrame / RGBDFrame"]
        Compress["Compression Engine<br/>JPEG · LZ4 · PNG · None"]
        Tick["Tick()<br/>flush outbound, dispatch inbound"]
    end

    subgraph Connections["Per-Client Connections"]
        Conn1["FRammsStreamConnection 1<br/>(FRunnable — recv thread)"]
        Conn2["FRammsStreamConnection 2"]
        ConnN["FRammsStreamConnection N"]
    end

    subgraph Outbound["Outbound: UE → Client"]
        Source["URammsStreamSourceComponent<br/>(bridges CameraCapture)"]
        CamCap["CameraCapture Subsystem<br/>SceneCapture2D → GPU readback"]
    end

    subgraph Inbound["Inbound: Client → UE"]
        Sink["URammsStreamSinkComponent<br/>(creates UTexture2D)"]
        Consumers["Downstream Consumers<br/>(CameraBridge, CameraWidget,<br/>ProjectionManager)"]
    end

    subgraph External["External Clients"]
        Python["Python bridge<br/>(ramms-tools)"]
        Custom["Custom RMSS client"]
    end

    CamCap -->|"OnFrameCaptured"| Source
    Source -->|"BroadcastRGBFrame /<br/>DepthFrame"| Broadcast
    Broadcast --> Compress
    Compress --> Server
    Server --> Conn1 & Conn2 & ConnN

    Conn1 & Conn2 & ConnN <-->|"TCP :30030"| Python & Custom

    Conn1 & Conn2 & ConnN -->|"InboundQueue"| Tick
    Tick -->|"OnNativeMessageReceived"| Sink
    Sink -->|"OnFrameReceived<br/>(UTexture2D)"| Consumers

    style Subsystem fill:#1a5276,color:#fff
    style Connections fill:#6c3483,color:#fff
    style Outbound fill:#1e8449,color:#fff
    style Inbound fill:#b7950b,color:#fff
    style External fill:#2c3e50,color:#fff
```

| Class | Role |
|---|---|
| **URammsStreamingSubsystem** | Game-instance subsystem. Owns the TCP server, manages connections, compression settings, and frame broadcasting. Persists across level transitions. |
| **FRammsStreamServer** | Threaded TCP listener (`FRunnable`). Accepts clients on a background thread, manages the connection pool, and broadcasts outbound messages to subscribers. |
| **FRammsStreamConnection** | Per-client handler with its own receive thread (`FRunnable`). Reads incoming RMSS messages into a thread-safe inbound queue; outbound messages are enqueued by the server and flushed during the server's send loop. |
| **URammsStreamSourceComponent** | Actor component bridging **CameraCapture** → RMSS server (outbound frames). Hooks into `CameraCaptureSubsystem::OnFrameCaptured` and forwards harvested frames. |
| **URammsStreamSinkComponent** | Actor component receiving frames from clients and surfacing them as `UTexture2D` resources for rendering, camera providers, or projection pipelines. |

---

## Data Flow

### Outbound: UE Scene → External Client

Scene capture data is forwarded to connected RMSS clients:

```mermaid
flowchart LR
    SC["SceneCapture2D<br/>(in-engine camera)"] -->|"GPU readback"| CC["CameraCapture<br/>Subsystem"]
    CC -->|"OnFrameCaptured<br/>(FCaptureData)"| SRC["URammsStream<br/>SourceComponent"]
    SRC -->|"BroadcastRGBFrame /<br/>BroadcastDepthFrame"| SUB["URammsStreaming<br/>Subsystem"]
    SUB -->|"compress +<br/>serialize"| SRV["FRammsStream<br/>Server"]
    SRV -->|"EnqueueOutbound"| C1["Connection 1"]
    SRV -->|"EnqueueOutbound"| C2["Connection 2"]
    C1 -->|"TCP"| PY["Python client"]
    C2 -->|"TCP"| OT["Other client"]

    style SC fill:#27ae60,color:#fff
    style PY fill:#2c3e50,color:#fff
    style OT fill:#2c3e50,color:#fff
```

1. **CameraCapture** performs GPU readback of `SceneCaptureComponent2D` render targets
2. **SourceComponent** receives `FCaptureData` via delegate and builds metadata JSON (intrinsics, extrinsics, dimensions)
3. **Subsystem** optionally compresses the payload (JPEG for RGB, LZ4 for depth) and broadcasts to the server
4. **Server** filters by channel subscription and enqueues to each matching connection
5. **Connection** flushes its outbound queue to the TCP socket

### Inbound: External Client → UE Textures

External frames (e.g., from a robot's cameras via Python) are received and
converted to GPU textures:

```mermaid
flowchart LR
    Robot["Robot RGBD<br/>Cameras"] -->|"ROS 2"| PY["Python Bridge<br/>(ramms-tools)"]
    PY -->|"RMSS TCP :30030"| CONN["FRammsStream<br/>Connection"]
    CONN -->|"InboundQueue"| SRV["FRammsStream<br/>Server.Tick()"]
    SRV -->|"OnNativeMessage<br/>Received"| SINK["URammsStream<br/>SinkComponent"]
    SINK -->|"ProcessImageMessage /<br/>ProcessDepthMessage"| TEX["UTexture2D<br/>(per channel)"]
    TEX -->|"OnFrameReceived<br/>delegate"| BRIDGE["URammsStream<br/>CameraBridge"]
    BRIDGE --> CAM["Camera Widget /<br/>Projection Manager"]

    style Robot fill:#2c3e50,color:#fff
    style PY fill:#1a5276,color:#fff
    style TEX fill:#b7950b,color:#fff
    style CAM fill:#1e8449,color:#fff
```

1. **External client** connects to TCP port 30030 and streams RMSS frame messages into UE (sending needs no `Subscribe`; a client that never subscribes is sent no frames back)
2. **Connection** receive thread parses the RMSS binary protocol and queues complete messages
3. **Server.Tick()** (called on the game thread) dequeues inbound messages and fires `OnNativeMessageReceived`
4. **SinkComponent** matches channel IDs, decodes JPEG / PNG images (on background tasks, see "Compressed images" below), and creates/updates `UTexture2D` (BGRA8 for color, R32F for depth, or arbitrary format via `"fmt"` metadata)
5. **Downstream consumers** (e.g., `URammsStreamCameraBridge` in the RammsUI plugin) receive the texture via `OnFrameReceived` delegate

### Threading Model

```mermaid
flowchart TB
    subgraph GameThread["Game Thread"]
        SubTick["Subsystem.OnTick()"]
        SrvTick["Server.Tick()<br/>dispatch inbound, cleanup dead conns"]
        SinkTick["SinkComponent.TickComponent()<br/>process PendingFrames → UTexture2D"]
        Broadcast["Subsystem.BroadcastXxxFrame()<br/>compress + enqueue outbound"]
    end

    subgraph AcceptThread["Server Thread (FRunnable)"]
        Accept["Accept loop<br/>listen → OnClientConnected"]
        FlushOut["Flush outbound queues<br/>for all connections"]
    end

    subgraph RecvThreads["Per-Connection Recv Threads"]
        Recv1["Connection 1<br/>recv loop → InboundQueue"]
        Recv2["Connection 2<br/>recv loop → InboundQueue"]
    end

    SubTick --> SrvTick
    SrvTick --> SinkTick
    Broadcast --> FlushOut
    Accept -->|"new FSocket"| Recv1 & Recv2
    Recv1 & Recv2 -->|"thread-safe<br/>queue"| SrvTick

    style GameThread fill:#1e8449,color:#fff
    style AcceptThread fill:#6c3483,color:#fff
    style RecvThreads fill:#b7950b,color:#fff
```

| Thread | Responsibility |
|---|---|
| **Game thread** | Subsystem tick, server tick (inbound dispatch + cleanup), sink texture creation, broadcast API calls |
| **Server thread** | TCP accept loop, outbound queue flushing for all connections |
| **Recv thread (×N)** | One per client — reads from socket, parses RMSS protocol, enqueues to inbound queue |

All cross-thread communication uses `FCriticalSection`-guarded arrays or
`TQueue`. The game thread never touches sockets directly.

---

## RMSS Protocol

Every message on the wire follows a fixed structure:

```
┌──────────────┬─────────────────────────┬───────────────────────┐
│  Header 32 B │  Metadata (UTF-8 JSON)  │  Payload (binary)     │
└──────────────┴─────────────────────────┴───────────────────────┘
```

### Header (32 bytes, little-endian)

```
Offset  Size  Field
──────  ────  ─────────────────────────────────────
0       4     Magic              "RMSS"
4       1     Version            1
5       1     MessageType        ERammsStreamMessageType
6       2     ChannelID          uint16 camera/stream identifier
8       2     Flags              uint16 bitfield (see below)
10      4     SequenceNum        uint32 monotonic counter
14      8     Timestamp          int64 microseconds since epoch
22      4     MetadataLen        uint32 JSON byte count
26      4     PayloadLen         uint32 binary payload byte count
30      2     Reserved           (zero)
```

**Flag bits:**

| Bit(s) | Name | Description |
|--------|------|-------------|
| 0 | `FLAG_COMPRESSED` | Payload is compressed |
| 1–2 | `FLAG_COMP_TYPE` | Compression codec (0=None, 1=LZ4, 2=JPEG, 3=PNG) |
| 3 | `FLAG_HAS_ALPHA` | Payload includes alpha channel |
| 4 | `FLAG_HIGH_PRIORITY` | Message should not be dropped under back-pressure |

### Message Types

```mermaid
flowchart LR
    subgraph Visual["Visual (renderable)"]
        RGB["FrameRGB<br/>0x01"]
        Depth["FrameDepth<br/>0x02"]
        RGBD["FrameRGBD<br/>0x03"]
        Img["ImageData<br/>0x10"]
    end

    subgraph Data["Data (non-renderable)"]
        Motion["FrameMotion<br/>0x04"]
        PC["PointCloud<br/>0x05"]
        Octo["OctoMap<br/>0x06"]
        Mesh["MeshBlocks<br/>0x07"]
        FD["FrameData<br/>0x11"]
    end

    subgraph Control["Control"]
        MetaOnly["MetadataOnly<br/>0xF0"]
        Sub["Subscribe<br/>0xF1"]
        Unsub["Unsubscribe<br/>0xF2"]
        Ack["Ack<br/>0xFD"]
        Err["Error<br/>0xFE"]
        Ping["Ping<br/>0xFF"]
    end

    style Visual fill:#27ae60,color:#fff
    style Data fill:#2980b9,color:#fff
    style Control fill:#7f8c8d,color:#fff
```

| Category | Name | Value | Description |
|----------|------|-------|-------------|
| **Visual** | `FrameRGB` | `0x01` | BGRA8 colour frame |
| **Visual** | `FrameDepth` | `0x02` | float32 depth per pixel (cm) |
| **Visual** | `FrameRGBD` | `0x03` | Fused RGB + depth frame |
| **Visual** | `ImageData` | `0x10` | Generic image data (external → UE) |
| **Data** | `FrameMotion` | `0x04` | float32×2 motion / optical-flow vectors |
| **Data** | `PointCloud` | `0x05` | Point-cloud data |
| **Data** | `OctoMap` | `0x06` | OctoMap spatial data |
| **Data** | `MeshBlocks` | `0x07` | A map's surface, block by block (see [Mesh blocks](#mesh-blocks-meshblocks-0x07)) |
| **Data** | `FrameData` | `0x11` | Generic frame (pixel format described by `"fmt"` metadata) |
| **Control** | `MetadataOnly` | `0xF0` | Metadata-only (no payload) |
| **Control** | `Subscribe` | `0xF1` | Client subscribes to channels: `{"channels": [1, 101]}`; no list (or `[]`) = every channel. Answered with `Ack`. A client is sent frames only once it has subscribed. |
| **Control** | `Unsubscribe` | `0xF2` | Client unsubscribes from channels: `{"channels": [1]}`; no list (or `[]`) = all of them (it is then sent nothing). No reply. |
| **Control** | `Ack` | `0xFD` | Server acknowledgement |
| **Control** | `Error` | `0xFE` | Server error response |
| **Control** | `Ping` | `0xFF` | Keep-alive (bidirectional) |

### Mesh blocks (`MeshBlocks`, `0x07`)

A map's surface, a block at a time, sent to UE by a mapper such as nvblox (through
rammp-ui-bridge's map streamer) or by `ramms-map` from
[ramms-tools](https://github.com/rammp-org/ramms-tools). Maps go on channel **200** unless the
sender says otherwise. `RammsStreamMeshBlocks.h` decodes them (`RammsMeshBlocks::Decode`, safe off
the game thread); ramms-tools' `ramms_tools.streaming.meshblocks` is the reference encoder, and both
are tested against the same golden bytes.

The map is a grid of cubic blocks, each holding the triangles of the surface inside it. A message
carries any number of blocks. A block sent again replaces the one the receiver has; a block with no
vertices removes it. Map data is never dropped: a sender that falls behind sends each block's latest
state once, rather than every change. The receiving side keeps it too: when a connection's inbound
queue (`MaxInboundQueueSize`, 64 by default) is full, its oldest frame makes room, and with only map
data and metadata-only messages (the map's pose among them) in it, the receive thread waits for the
game thread to take some, so the sender waits as well (TCP's own backpressure) rather than a map change
or a pose being lost.

**Payload** — the blocks one after another, little-endian, no padding:

| Field | Type | Meaning |
|---|---|---|
| `ix, iy, iz` | `int16` ×3 | Block index; its low corner is `index × block_size` |
| `n` | `uint16` | Vertex count; `0` (with `t = 0`) removes the block |
| `t` | `uint16` | Triangle count |
| `position` | `uint16[n][3]` | `p = corner + (q / 65535 × 2 − 0.5) × block_size`: half a block of margin each side |
| `colour` | `uint8[n][3]` | RGB |
| `normal` | `int8[n][2]` | Octahedral, each component ÷ 127 |
| `triangle` | `uint16[t][3]` | Vertex indices, counter-clockwise seen from the side the normals face |

Positions are metres in the map's frame, in ROS's convention (right-handed, x forward, y left,
z up). The receiver converts them to UE's (centimetres, y flipped, winding reversed). A payload
is never compressed.

**Metadata:**

| Key | Meaning |
|---|---|
| `format` | `"mesh_blocks_v1"` |
| `layer` | Which map this is, e.g. `"mesh"`; a receiver can show several |
| `frame` | The map's frame, e.g. `"odom"` |
| `units` | `"m"` |
| `block_size` | Block edge in metres (any size; nvblox's is 8 voxels) |
| `voxel_size` | The mapper's voxel size in metres, for display |
| `epoch` | Changes when the mapper restarts or the map is reset: a receiver that sees a new epoch clears the layer |
| `clear` | `true`: clear the layer before applying these blocks (a full resend starts with one) |
| `blocks` | The number of blocks in the payload |
| `part`, `parts` | A large update split across messages: part *i* of *n*, each a whole set of blocks |
| `source` | What sent it, for logs |

**Pose** — where the map is relative to the robot, sent as `MetadataOnly` (`0xF0`) on the map's
channel:

```json
{"type": "pose", "layer": "mesh", "frame": "odom", "child_frame": "base_link",
 "position": [x, y, z], "orientation": [qx, qy, qz, qw]}
```

`child_frame`'s pose in `frame`, ROS convention. RammpUI's world is fixed to the robot, so it places
the map by the inverse of this pose. `RammsMeshBlocks::ParsePose` reads it.

### Client Connection Lifecycle

```mermaid
sequenceDiagram
    participant C as RMSS Client
    participant S as FRammsStreamServer
    participant Conn as FRammsStreamConnection

    C->>S: TCP connect (:30030)
    S->>Conn: OnClientConnected(socket)
    Conn->>Conn: Start recv thread

    Note over S,C: no frames until the client subscribes
    C->>Conn: Subscribe (channels=[1])
    Conn->>S: HandleControlMessage
    S->>C: Ack

    loop Every frame
        S->>Conn: EnqueueOutbound(FrameRGB, ch=1)
        Conn->>C: [Header][Metadata JSON][BGRA8 payload]
    end

    C->>Conn: Ping
    Conn->>C: Ping (echo)

    C->>Conn: Unsubscribe (channels=[1])
    Conn->>S: HandleControlMessage
    Note over S,C: no frames on channel 1 any more

    C->>Conn: TCP disconnect
    Conn->>S: OnDisconnected
    S->>S: CleanupDisconnected()
```

### Metadata JSON

The metadata block carries per-frame context as UTF-8 JSON:

```json
{
  "width": 1280,
  "height": 720,
  "format": "BGRA8",
  "intrinsics": { "fx": 918.5, "fy": 916.4, "cx": 641.3, "cy": 367.9 },
  "transform": { "position": [0, 0, 100], "rotation": [0, 0, 0, 1] }
}
```

Fields are optional and vary by message type. The `"format"` field is used by
`FrameData` messages to describe arbitrary pixel formats. Camera intrinsics and
extrinsics are forwarded from the CameraCapture subsystem by the source
component.

#### Camera lens

`"intrinsics"` describes a pinhole camera by default: `fx`, `fy`, `cx`, `cy`
in pixels. A camera whose image is not a pinhole one adds its lens model and
coefficients, in ROS `CameraInfo` terms, so a sender forwarding a
`CameraInfo` sends its `distortion_model` and `d` as they are:

```json
"intrinsics": {
  "fx": 484.67, "fy": 484.67, "cx": 639.83, "cy": 399.83,
  "distortion_model": "equidistant",
  "d": [0.031329, -0.027551, 0.0027694, 0.0]
}
```

| `distortion_model` | `d` | A ray θ off the optical axis lands |
|---|---|---|
| absent or `pinhole` | none | `f tan θ` from the principal point |
| `plumb_bob` | k1 k2 p1 p2 k3 | the pinhole point, with Brown-Conrady radial and tangential distortion (OpenCV `projectPoints`) |
| `rational_polynomial` | k1 k2 p1 p2 k3 k4 k5 k6 | the same, with the rational radial term |
| `equidistant` (also `fisheye`, `kannala_brandt`) | k1 k2 k3 k4 | `f θd`, `θd = θ (1 + k1 θ² + k2 θ⁴ + k3 θ⁶ + k4 θ⁸)`, with θ the angle from the optical axis |

The fisheye polynomial is OpenCV's, and agrees with `cv::fisheye::projectPoints`
for every ray in front of the camera. They part past 90°: RammsUI takes θ as
the angle from the optical axis (`atan2(r, z)`), so a lens that sees beside
and behind its own plane is drawn there, while OpenCV takes `atan(r / z)`,
which folds such a ray into the front. A receiver using OpenCV's projection
should not assume it covers that range.

RammsStreaming carries the metadata as it is. RammsUI reads the lens and
projects through it (its README's *Lens models*). A receiver that knows only
pinholes keeps working from `fx`..`cy`, but places a distorted image wrongly
away from its centre, so a sender to such a receiver converts the image to a
pinhole first and sends that pinhole's intrinsics (`ramms-bag --convert`).
UE-side cameras (CameraCapture) are pinholes and send no model.

#### Depth dimensions

A camera with separate depth intrinsics captures depth at its own resolution,
so **depth is not always `w` x `h`**. Two keys carry the depth grid:

| Key | Meaning |
|---|---|
| `depth_w`, `depth_h` | The grid the depth payload is actually in. |

Which message carries what:

- **`FrameDepth`** — the payload is depth alone, so `w`/`h` describe the depth
  grid, and `depth_w`/`depth_h` repeat them explicitly.
- **`FrameRGBD`** — `w`/`h` describe the RGB half (what the JPEG or BGRA block
  decodes to) and `depth_w`/`depth_h` describe the depth half. Reshaping the
  depth half by `w`/`h` is wrong whenever the two differ.

**Reshape depth by `depth_w`/`depth_h` when they are present**, falling back to
`w`/`h` when they are not — that fallback is what every sender produced before
these keys existed, and it remains correct for the common case where the two
grids match.

The **wire format** is compatible: the binary header is unchanged, so `VERSION`
stays at 1, and the two new keys are additions a client that does not read them
can ignore.

The **behaviour** is not identical, and a client cannot opt out of the change by
ignoring the new keys. On a `FrameDepth` message whose grids differ, `w`/`h` now
report the depth dimensions where they previously reported the colour ones.
That is a fix — the old values described a buffer the payload was not in, so a
client that trusted them reshaped depth by the wrong size, giving a truncated or
skewed image at best and a read past the end of the payload for a client that
did not check the length — but a client that compensated for the old behaviour
by deriving depth dimensions some other way will now be compensating twice.
Where the grids match, nothing changes.

---

## Components

### URammsStreamingSubsystem (GameInstanceSubsystem)

Central manager for the streaming server and frame broadcasting.

| Method / Property | Description |
|---|---|
| `StartServer(Port, MaxClients)` | Start the TCP server (default: port 30030, 8 max clients). |
| `StopServer()` | Stop the server and disconnect all clients. |
| `IsServerRunning()` | Returns `true` if the server is accepting connections. |
| `GetConnectionCount()` | Number of active client connections. |
| `BroadcastRGBFrame(Channel, PixelData, W, H, Metadata)` | Push a BGRA8 RGB frame to all subscribers on a channel. |
| `BroadcastDepthFrame(Channel, DepthData, W, H, Metadata, DepthW, DepthH)` | Push a float32 depth frame. `DepthW`/`DepthH` default to 0, meaning "same as W/H". |
| `BroadcastRGBDFrame(Channel, PixelData, DepthData, W, H, Metadata, DepthW, DepthH)` | Push a fused RGBD frame. `W`/`H` describe the RGB half; `DepthW`/`DepthH` the depth half. |
| `BroadcastMotionFrame(Channel, MotionData, W, H, Metadata)` | Push a `FrameMotion` frame: interleaved float32 x,y per pixel (`rg32f`), never compressed. |
| `BroadcastFrameData(Channel, Data, W, H, Format, Metadata)` | Push a `FrameData` frame in the named pixel format (`mono8`, `float32` ...), never compressed. A known format must fill `W`×`H` exactly. |
| `BroadcastEncodedFrame(Type, Channel, Payload&&, W, H, Metadata, StreamKey)` | C++: push a frame already in its wire format, taking the payload over; the metadata is sent as given. `StreamKey` (default: from the metadata) says which stream of the channel it is. |
| `IsChannelWanted(Channel)` | Whether a connected client would be sent a frame on the channel: one that subscribed to it, or to every channel. A client that never subscribed does not count. Every `Broadcast*` skips a channel nobody wants. |
| `MakeStreamKey(StreamId, Actor, Camera)` / `StreamKeyFromMetadata(Json)` | C++: the key that tells the streams of one channel apart (its frames' `stream_id`, `actor` and `camera`), so a newer frame replaces only a queued older frame of the same stream. |
| `GetLastServerError()` | Why the last `StartServer` failed, e.g. the port is already in use by another program. |
| `MaxOutboundQueueSize` | Messages queued per client (default 32); see `FRammsStreamConnection` below. |
| `OnMessageReceived` | Blueprint delegate fired when an inbound message arrives. |
| `OnNativeMessageReceived` | Native (C++) delegate with full `FRammsStreamMessage` payload. |
| `bEnableCompression` | Global toggle — JPEG for RGB, LZ4 for depth. |
| `JpegQuality` | JPEG quality (1–100, default 85). |

### URammsStreamSourceComponent (ActorComponent)

Bridges the **CameraCapture** plugin into the RMSS server for outbound streaming.

| Property | Type | Description |
|---|---|---|
| `ChannelID` | `int32` | RMSS channel for this source (clients subscribe to channels). |
| `bStreamRGB` | `bool` | Forward RGB frames. |
| `bStreamDepth` | `bool` | Forward depth frames. |
| `bStreamRGBD` | `bool` | Forward fused RGBD (overrides individual RGB/Depth if true). |
| `CameraFilter` | `FString` | Only forward frames from cameras whose ID contains this string. |
| `bExactCameraFilter` | `bool` | `CameraFilter` is the exact name of a camera component on this actor, not a substring of any camera's id. |
| `bStreamMotion` | `bool` | Forward motion vectors as `FrameMotion` on `ChannelID + 200` (default off). |
| `bStreamSegmentation` | `bool` | Forward the segmentation class mask as `FrameData` `mono8` on `ChannelID + 300` (default off). |
| `StreamName` | `FString` | With `bExactCameraFilter`, the camera's name in the stream ids and `group`; otherwise (and when empty) the camera component's name is used. |

Per camera with base channel `C`, the source sends (only the enabled ones):

| role | message | channel | `stream_id` | `fmt` |
|---|---|---|---|---|
| color | `FrameRGB` | `C` | `camera/<name>/color` | `bgra8` |
| depth | `FrameDepth` | `C+100` | `camera/<name>/depth` | `float32` (cm) |
| motion | `FrameMotion` | `C+200` | `motion/<name>` | `rg32f` (pixels per frame) |
| mask | `FrameData` | `C+300` | `mask/<name>` | `mono8` (fine class per pixel) |

Each of these frames keeps the metadata keys the source has always sent (`w`, `h`, `depth_w`, `depth_h`,
`frame`, `timestamp`, `camera`, `actor`, `transform`, `intrinsics`) and adds `stream_id`, `group` (the
stream name), `role`, `name` (`"<name> Color"` ...) and `fmt`. `actor` is the object path of the actor that
owns the camera. `w`/`h` always describe the payload: the depth grid on a depth frame (also `unit: "cm"`), the
motion grid on a motion frame (also `motion_w`/`motion_h`), the class-mask grid on a mask frame. Mask frames
add `material_params` and `MaterialScalarParameters` (both `{"NumSegmentIDs": N}`, with every value in the mask
below N: the table's highest class or reserved value + 1, or the frame's highest value + 1 if that is higher;
the second key is the one rammp-ui's camera bridge reads), `classes` (`{"<value>": "<fine class>"}`) and
`reserved` (the reserved stencil values, which can appear in the mask unnamed, see below) from CameraCapture's
segmentation class table. The fused RGBD path (`bStreamRGBD`) sends exactly what it always has.
`FRammsCameraStreams` (`RammsCameraStreams.h`) holds these conventions as plain functions.

The stream ids, roles and groups match the conventions ramms-tools and rammp-ui use; the message types are
UE's own (colour is `FrameRGB`, which `URammsStreamSinkComponent` does not turn into a texture: it takes colour
as `ImageData`). Names are not unique across robots (two robots can each have a `front` camera), so a client
picks a robot's camera by `actor` (and channel), never by name alone. A role is built and sent only while a
client has subscribed to its channel (or to every channel), so an idle server -- or one whose clients only send
into UE -- costs no copies. A source with a substring (or empty) `CameraFilter` sends several cameras on its
channels; each camera's frames are their own stream (their `stream_id`, `actor` and `camera` make the stream
key), so a slow client still gets the latest frame of every camera.

The mask is CameraCapture's custom-depth stencil. While segmentation is on, every primitive renders custom
depth with its class value as stencil, which overwrites stencils something else set: RammsUI's
`URammsCameraProjectorComponent` filters its target surfaces by stencil (`TargetStencilValue`, 200) and its
projective grid mesh writes one (`PGMCustomStencilValue`, 1). A world that uses both lists those values in
`ReservedStencilValues` (`[/Script/CameraCapture.CameraCaptureSegmentationSettings]` in `DefaultGame.ini`):
surfaces already rendering custom depth with a reserved value keep it and appear in the mask as that value.

### URammsStreamSinkComponent (ActorComponent)

Receives frames from connected clients and creates `UTexture2D` resources.

| Property / Method | Description |
|---|---|
| `ListenChannels` (`TArray<int32>`) | Channels this sink subscribes to. Empty = listen to all channels. |
| `OnFrameReceived` | Delegate: `(int32 Channel, UTexture2D* Texture, const FString& Metadata, ERammsStreamMessageType Type)` |
| `GetLatestTexture(ChannelID)` | Returns the most recent `UTexture2D` for a channel. |
| `GetLatestRawData(ChannelID, OutData)` | Copy latest raw pixel bytes for CPU consumers (e.g., CPU PGM). |
| `GetLatestPixelFormat(ChannelID)` | Returns `EPixelFormat` of the latest frame data. |

**Texture creation:** The sink automatically creates or updates per-channel
textures — BGRA8 for color (`ProcessImageMessage`), R32F or G16 for depth
(`ProcessDepthMessage`), or arbitrary format via `"fmt"` metadata
(`ProcessFrameDataMessage`). Texture updates happen on the game thread during
`TickComponent`.

**Format normalization:** The `fmt` metadata field is case-insensitive
(normalized to lowercase on parse), consistent across all `Process*` methods.

**Color format support:** `ProcessImageMessage` accepts `bgra8`, `rgba8`,
`rgb8` and `bgr8`. The latter three are converted to BGRA8 on CPU before
texture creation (GPU does not support `PF_R8G8B8` on D3D11/D3D12): `rgba8` is
swizzled, while the three-channel pair is expanded and gains an alpha byte,
with `rgb8` swapping its outer channels and `bgr8` already in BGRA's order.
After conversion, the broadcast metadata `fmt` is rewritten to `"bgra8"` so
downstream consumers see the actual texture format.

The three-channel encodings are accepted on `ImageData` (0x10) only.
`ProcessFrameDataMessage` resolves its format through `ResolvePixelFormat`,
which knows neither `rgb8` nor `bgr8`, so a producer sending colour as
`FrameData` (0x11) is still rejected. Send colour as `ImageData`.

`bgr8` matters because it is what ROS and OpenCV produce by default, so a
bridge forwarding a `sensor_msgs/Image` encoding straight through sends it.
Note that relabelling `bgr8` as `rgb8` is not a workaround: the payload is
accepted and the image renders with red and blue swapped.

**Compressed images:** an `ImageData` (0x10) frame may carry a JPEG or PNG
image instead of raw pixels, so a producer that already has its frames as JPEG
(a ROS `sensor_msgs/CompressedImage` -- the robot's fisheyes publish 1280x800
JPEG at about 110 KB a frame, against 4 MB of BGRA) can send them as they are.
A frame is compressed when its header carries the JPEG or PNG compression flag
(`FLAG_COMPRESSED` with codec 2 or 3 -- what `ramms_tools`'
`StreamSender.send_image(..., compression=Compression.JPEG)` sets) or when its
`fmt` is `"jpeg"`, `"jpg"` or `"png"`. `w`/`h` may be left out: the image's own
size is used.

The image is decoded off the game thread, on a background task
(`RammsStreamImage::DecodeToBGRA8`, UE's `ImageWrapper`), one at a time per
channel: a frame that arrives while its channel is still decoding waits, and
replaces any older one already waiting, so a slow decode drops frames instead
of falling behind. The decoded image becomes the channel's BGRA8 texture on the
next tick, broadcast with its metadata's `fmt` rewritten to `"bgra8"` and
`w`/`h` set to the image's size, like any converted frame; the rest of the
metadata (`intrinsics`, `transform` ...) passes through unchanged. An image
that fails to decode leaves the channel's last frame in place and is logged
(the first failure on a channel, then every 100th). LZ4-compressed `ImageData`
is not decoded: it is dropped with a warning.

**Depth format support:** `ProcessDepthMessage` supports both `float32`/R32F
(values in cm) and `16uc1`/G16 (uint16, values in mm). Format is auto-detected
from the `fmt` metadata field.

**Texture reuse safety:** Textures are recreated when pixel format changes (not
just dimensions), preventing format mismatch when a channel switches between
e.g. R32F and G16 depth.

**Texture caching:** New textures are only cached in `ChannelTextures` after the
first successful mip data write, preventing stale entries on creation failure.

**Overflow protection:** Large-frame pixel conversions (3-channel→BGRA8, RGBA8→BGRA8)
use `int64` arithmetic for size computations to prevent `int32` overflow on
large images.

### FRammsStreamServer (FRunnable)

Low-level TCP server managing the client connection pool.

| Method | Description |
|---|---|
| `StartListening()` / `StopListening()` | Start or stop the accept / send thread. `StartListening` refuses a port another program already listens on (`GetLastError()` says so); a port of 0 binds any free one (`GetPort()` then reports it). |
| `BroadcastToSubscribers(Message, StreamKey)` | Queue a message for all clients subscribed to the message's channel (a client that never subscribed gets none). Thread-safe; never waits on a client. |
| `SendTo(ConnectionId, Message)` | Queue a message for a specific client, subscribed or not. |
| `HasSubscriber(Channel)` | Whether a connected client would be sent a message on the channel: it subscribed to that channel, or to every channel. |
| `Tick()` | Game-thread tick: dispatch inbound, cleanup dead connections. |

**Subscriptions.** A client is sent broadcasts (frames) only after it has sent `Subscribe`. One that never
subscribes -- a client that only sends into UE, say -- gets nothing but the replies to its own requests (acks,
pongs): it does not make a channel wanted, so it costs no frame building, and it is never queued frames it
would not read. `Subscribe` with `"channels"` adds those channels; without them (or with `[]`) it means every
channel. `Unsubscribe` with `"channels"` removes those (from "every channel" too); without them it removes
everything, after which the client is sent nothing.

**Send model.** Broadcasting only queues. The send thread copies the connection list under the lock and
sends outside it; each client's socket is non-blocking and takes what it can, and the rest of a message is
sent on a later pass, so a slow or stalled client delays only its own streams, never the game thread or other
clients. A client that takes no data for 5 s while a message waits for it is dropped. A client that cannot
keep up is sent the latest frame of every stream: a newer frame takes the place of a queued older one of the
same stream (channel, message type and stream key -- the frames' `stream_id`, `actor` and `camera`), keeping
that stream's turn in the queue, so no stream is starved by the ones queued after it each tick, and several
cameras sent on one channel each keep their latest frame. At `MaxOutboundQueueSize` the oldest queued frame
makes room (control messages are kept).

**Statistics** (atomic counters):

| Counter | Description |
|---|---|
| `TotalBytesSent` | Cumulative bytes sent to all clients. |
| `TotalBytesReceived` | Cumulative bytes received from all clients. |
| `FramesSent` | Total messages sent. |
| `FramesDropped` | Frames dropped from outbound queues: replaced by a newer frame of their stream, or pushed out by a full queue. |
| `TotalConnectionsAccepted` | Lifetime count of accepted connections. |

### FRammsStreamConnection (FRunnable)

Per-client TCP handler running on its own receive thread.

| Property / Method | Description |
|---|---|
| `SubscribedChannels` (`TSet<uint16>`) | Channels this client subscribed to by number (empty and not `bSubscribedToAll`: it is sent nothing). |
| `bSubscribedToAll` / `UnsubscribedChannels` | Subscribed to every channel (a `Subscribe` without channels), but those taken out since. |
| `WantsChannel(Channel)` | Whether this client is sent broadcasts on the channel. |
| `PreferredCompression` | Compression requested by the client (`None`, `LZ4`, `JPEG`, `PNG`). |
| `EnqueueOutbound(Message, bDropOldest, OutDropped, StreamKey)` | Queue a message for sending: a frame takes the place of a queued frame of the same stream (channel, type, stream key), the oldest frame makes room when full. |
| `FlushOutbound(OutBytesSent)` | Send what the socket takes now, without waiting (called by the send thread). |
| `DequeueInbound(OutMessage)` | Retrieve the next received message (thread-safe). |
| `MaxOutboundQueueSize` | Messages queued per connection (default: 32). |

---

## Compression

```mermaid
flowchart LR
    Raw["Raw Frame Data"] --> Check{"bEnable<br/>Compression?"}
    Check -->|No| None["None<br/>(raw bytes)"]
    Check -->|Yes| TypeCheck{"Frame Type?"}
    TypeCheck -->|"RGB / RGBD"| JPEG["JPEG<br/>(quality: JpegQuality)"]
    TypeCheck -->|"Depth / Motion"| LZ4["LZ4<br/>(fast lossless)"]
    None --> Header["Set header flags"]
    JPEG --> Header
    LZ4 --> Header
    Header --> Wire["Send on wire"]
```

| Mode | Description | Default Use |
|---|---|---|
| **None** | Raw, uncompressed bytes | Debugging, low-latency LAN |
| **LZ4** | Fast block compression (lossless) | Depth and motion-vector frames |
| **JPEG** | Lossy (quality configurable via `JpegQuality`) | RGB frames |
| **PNG** | Lossless | Colour frames requiring exact fidelity |

Compression is encoded in the header `Flags` field (bits 0–2) and can be
configured globally on the subsystem or per-client via `PreferredCompression`.

Inbound, the sink decodes JPEG and PNG `ImageData` frames (see
`URammsStreamSinkComponent`, "Compressed images").

---

## Usage

### C++ — Broadcasting Frames (Outbound)

```cpp
// Get the streaming subsystem (persists across levels)
auto* StreamSub = GetGameInstance()->GetSubsystem<URammsStreamingSubsystem>();

// Start the server on port 30030
StreamSub->StartServer(30030, 8);

// Broadcast an RGB frame to channel 1
StreamSub->BroadcastRGBFrame(
    /*ChannelID=*/ 1,
    PixelData,      // TArray<uint8> BGRA8
    1280, 720,
    TEXT("{\"intrinsics\":{\"fx\":918.5,\"fy\":916.4,\"cx\":641.3,\"cy\":367.9}}")
);
```

### C++ — Receiving Frames (Inbound)

```cpp
// In your actor's BeginPlay:
SinkComponent->OnFrameReceived.AddDynamic(this, &AMyActor::OnFrame);

void AMyActor::OnFrame(int32 Channel, UTexture2D* Texture,
                        const FString& Metadata, ERammsStreamMessageType Type)
{
    // Texture is ready for materials, UMG Image widgets, etc.
    // For CPU access (e.g., PGM):
    TArray<uint8> RawData;
    if (SinkComponent->GetLatestRawData(Channel, RawData))
    {
        // Process raw pixel bytes...
    }
}
```

### Blueprint — Typical Setup

```
BP_MobileDisplay (Actor):
  ├── URammsStreamSinkComponent      (ListenChannels: [1, 2])
  ├── URammsStreamCameraBridge       (auto-discovers sink)
  └── URammsCameraProjectionManager  (consumes camera provider)

On BeginPlay:
  1. Get RammsStreamingSubsystem
  2. Call StartServer(30030)
  3. Sink begins receiving frames automatically
```

### Python Client

The companion **ramms_tools** package provides ready-made helpers:

```python
from ramms_tools import RammsClient

client = RammsClient("localhost", 30030)
client.subscribe(channel=1)          # Subscribe to channel 1
for frame in client.frames():
    # frame.image    — numpy array (H, W, 4) uint8 BGRA
    # frame.depth    — numpy array (H, W) float32
    # frame.metadata — dict with intrinsics, transform, etc.
    pass
```

---

## Port Assignment

| Service | Default Port |
|---|---|
| UE Remote Control (HTTP) | 30010 |
| UE Remote Control (WebSocket) | 30020 |
| **RMSS Binary Streaming** | **30030** |

The port is configurable on `URammsStreamingSubsystem` before calling
`StartServer()`.

---

## Plugin Dependencies

| Plugin | Reason |
|---|---|
| **CameraCapture** | Required by `URammsStreamSourceComponent` for GPU frame capture and readback. |
