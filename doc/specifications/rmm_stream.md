# RMM video stream

The remote machine monitor answers one request at a time on one connection, so polling
`capture.screenshot` gives at most a few frames a second and every frame waits behind debug calls. The
video stream is a second listener that pushes monitor 0's frames as they are drawn, compressed, to up to
four viewers.

## Turning it on

- On the command line: `--monitor-stream-port PORT`, with or without `--monitor-port`.
- Over the monitor: `capture.stream.start port=PORT fps=N`. Port 0 takes any free port; the reply's `port`
  is the one bound. `fps` is 1..60, default 30. Calling it again while the stream runs changes `fps`; a
  different port is refused until `capture.stream.stop`.
- `capture.stream.status` returns `port`, which is 0 when off, `fps`, `clients`, `frames` and `bytes` sent
  to every client together, and `dropped`, the frames drawn while the sender was still busy with the last
  one.

The stream binds the monitor's address, `[General] rmm_listen_addr`, default 127.0.0.1, and lets in only
the clients the monitor would, `rmm_allow_addr` and `rmm_allow_mask`. It never pauses the machine: a slow
viewer gets fewer frames, the guest runs on.

## Wire format

All integers are little endian. On connect the server sends one text line:

    RMMSTREAM 1 rgb24 zstd\n

Then frames, each a 24-byte header and its payload:

| offset | size | field |
|---|---|---|
| 0 | 4 | `RMF1` |
| 4 | 4 | seq, counting the frames staged for sending; gaps are frames this client did not get |
| 8 | 2 | width |
| 10 | 2 | height |
| 12 | 1 | flags: bit 0 set for a key frame |
| 13 | 1 | format: 1 is RGB24, three bytes a pixel in R, G, B order, rows top to bottom |
| 14 | 2 | 0 |
| 16 | 4 | raw length, width * height * 3 |
| 20 | 4 | payload length |
| 24 | payload length | one zstd frame |

The payload decompresses to raw length bytes. In a key frame they are the picture. Otherwise they are the
picture XORed byte for byte with the previous frame this client got, which always has the same size: an
unchanged screen is all zeros and costs a few dozen bytes. A client gets a key frame first, after every size
change and at least every 2 seconds. A stopped machine draws nothing; then a client that has no frame yet,
or none for 2 seconds, gets the last frame drawn, as `capture.screenshot` would return it, so a viewer of a
paused machine sees its screen and keeps getting a key frame every 2 seconds.

The client sends nothing; closing the connection ends it. A client that cannot take a frame within 2
seconds is dropped.
