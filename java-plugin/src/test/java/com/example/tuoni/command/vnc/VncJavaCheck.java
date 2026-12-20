package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.common.configuration.JsonConfiguration;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.SerializationException;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.ValidationException;
import java.io.InputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;

/** Executable configuration, relay-codec, and Java bridge lifecycle fixture. */
public final class VncJavaCheck {
  public static void main(String[] args) throws Exception {
    checkConfiguration();
    checkRelayCodec();
    checkBridge();
    System.out.println("VNC Java configuration, relay stream, bridge and cleanup verified.");
  }

  private static void checkConfiguration() throws Exception {
    VncCommandConfiguration defaults = parse("{\"port\":5901}");
    require(defaults.bindAddress().equals("0.0.0.0") && defaults.maxFps() == 8,
        "Configuration defaults");
    require(!defaults.viewOnly() && defaults.clipboard(), "Input defaults");
    require(Arrays.equals(bytes(defaults.toPayload()), new byte[] {
        1, 3, 8, 0, 0x0d, 0x17, 7, 0,
        '0', '.', '0', '.', '0', '.', '0'
    }), "Native startup payload");

    VncCommandConfiguration restricted = parse("""
        {"port":65535,"bindAddress":"::1","maxFps":30,"viewOnly":true,"clipboard":true}
        """);
    require(Arrays.equals(bytes(restricted.toPayload()), new byte[] {
        1, 2, 30, 0, (byte) 0xff, (byte) 0xff, 3, 0, ':', ':', '1'
    }), "View-only startup payload");

    expectValidation("{}");
    expectValidation("{\"port\":0}");
    expectValidation("{\"port\":5901,\"maxFps\":31}");
    expectValidation("{\"port\":5901,\"port\":5902}");
    expectValidation("{\"port\":5901,\"unknown\":true}");
    expectValidation("{\"port\":5901} trailing");
    expectValidation("{\"port\":5901,\"bindAddress\":null}");
    expectValidation("{\"port\":5901,\"bindAddress\":\"\\ufeff127.0.0.1\"}");
  }

  private static void checkRelayCodec() throws Exception {
    ByteBuffer data = VncRelayCodec.encode(
        VncRelayCodec.TYPE_DATA, ByteBuffer.wrap(new byte[] {1, 2, 3}));
    ByteBuffer notice = VncRelayCodec.encode(
        VncRelayCodec.TYPE_NOTICE, StandardCharsets.UTF_8.encode("ready \u20ac"));
    ByteBuffer combined = ByteBuffer.allocate(data.remaining() + notice.remaining())
        .put(data).put(notice).flip();
    byte[] wire = bytes(combined);

    VncRelayCodec decoder = new VncRelayCodec();
    List<Integer> types = new ArrayList<>();
    List<byte[]> values = new ArrayList<>();
    for (int[] range : new int[][] {{0, 2}, {2, 7}, {7, wire.length - 1},
        {wire.length - 1, wire.length}}) {
      ByteBuffer part = ByteBuffer.wrap(wire, range[0], range[1] - range[0])
          .slice().asReadOnlyBuffer();
      decoder.accept(part, range[1] == wire.length, (type, value) -> {
        types.add(type);
        values.add(bytes(value));
      });
      require(part.position() == 0, "Decoder mutated caller position");
    }
    require(types.equals(List.of(VncRelayCodec.TYPE_DATA, VncRelayCodec.TYPE_NOTICE)),
        "Split/combined record types");
    require(Arrays.equals(values.get(0), new byte[] {1, 2, 3}), "Split DATA value");
    require(new String(values.get(1), StandardCharsets.UTF_8).equals("ready \u20ac"),
        "Split NOTICE value");

    ByteBuffer oversized = ByteBuffer.allocate(5).order(ByteOrder.LITTLE_ENDIAN)
        .put((byte) VncRelayCodec.TYPE_DATA).putInt(VncRelayCodec.MAX_PAYLOAD_BYTES + 1).flip();
    expectSerialization(() -> new VncRelayCodec().accept(
        oversized, false, (type, value) -> {}));
    expectSerialization(() -> new VncRelayCodec().accept(
        ByteBuffer.wrap(new byte[] {2, 1}), true, (type, value) -> {}));
  }

  private static void checkBridge() throws Exception {
    checkWebBrand();
    InetAddress loopback = InetAddress.getByName("127.0.0.1");
    int port = freePort(loopback);
    ArrayBlockingQueue<byte[]> updates = new ArrayBlockingQueue<>(8);
    VncBridgeJob bridge = new VncBridgeJob(
        new VncCommandConfiguration(port, "127.0.0.1", 8, false, true),
        update -> updates.add(bytes(update)));
    bridge.bind();
    bridge.start();

    try {
      String token;
      try (Socket pageClient = new Socket(loopback, port)) {
        pageClient.setSoTimeout(2000);
        pageClient.getOutputStream().write(("GET / HTTP/1.1\r\nHost: 127.0.0.1:"
            + port + "\r\nConnection: close\r\n\r\n").getBytes(StandardCharsets.US_ASCII));
        String page = new String(pageClient.getInputStream().readAllBytes(), StandardCharsets.UTF_8);
        require(page.startsWith("HTTP/1.1 200 OK") && page.contains("<canvas")
            && page.contains("default-src 'none';") && !page.contains("img-src"),
            "Web UI response");
        require(page.contains("<strong>Beacon</strong>")
            && !page.contains("@@USER@@") && !page.contains("@@TOKEN@@")
            && page.contains("id=\"fit\"") && page.contains("id=\"actual\"")
            && page.contains("id=\"fullscreen\"") && page.contains("Fit · —"),
            "Web UI operator controls");
        require(page.contains("getBoundingClientRect()")
            && page.contains("Math.floor((event.clientX-box.left)*framebufferWidth/box.width)")
            && page.contains("Math.floor((event.clientY-box.top)*framebufferHeight/box.height)")
            && page.contains("main.clientWidth-parseFloat(style.paddingLeft)")
            && page.contains("main.clientHeight-parseFloat(style.paddingTop)"),
            "Web UI framebuffer scaling and pointer mapping");
        require(!page.contains("@@TOKEN@@"), "Web UI retained its capability placeholder");
        String prefix = "/vnc/";
        int start = page.indexOf(prefix);
        int end = start < 0 ? -1 : page.indexOf("/ws", start + prefix.length());
        require(start >= 0 && end > start, "Web UI capability path");
        token = page.substring(start + prefix.length(), end);
      }
      require(updates.poll(150, TimeUnit.MILLISECONDS) == null,
          "Web UI page request attached a target viewer");

      try (Socket browser = new Socket(loopback, port)) {
        browser.setSoTimeout(2000);
        browser.getOutputStream().write(("GET /vnc/" + token + "/ws HTTP/1.1\r\n"
            + "Host: 127.0.0.1:" + port + "\r\nUpgrade: websocket\r\n"
            + "Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
            + "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
            + "Origin: http://127.0.0.1:" + port + "\r\n\r\n")
            .getBytes(StandardCharsets.US_ASCII));
        require(readHttpHeader(browser.getInputStream()).startsWith(
            "HTTP/1.1 101 Switching Protocols"), "WebSocket upgrade");
        record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH);

        byte[] webClientBytes = "RFB 003.008\n".getBytes(StandardCharsets.US_ASCII);
        browser.getOutputStream().write(maskedFrame(2, webClientBytes));
        require(Arrays.equals(record(updates.poll(2, TimeUnit.SECONDS),
            VncRelayCodec.TYPE_DATA), webClientBytes), "WebSocket client DATA");

        byte[] maximumClipboard = new byte[VncRelayCodec.MAX_PAYLOAD_BYTES + 8];
        maximumClipboard[0] = 6;
        maximumClipboard[4] = 0;
        maximumClipboard[5] = 4;
        int relayedClipboard = 0;
        browser.getOutputStream().write(maskedFrame(2, maximumClipboard));
        while (relayedClipboard < maximumClipboard.length) {
          byte[] piece = record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_DATA);
          require(Arrays.equals(piece, 0, piece.length, maximumClipboard,
              relayedClipboard, relayedClipboard + piece.length),
              "Split WebSocket ClientCutText bytes");
          relayedClipboard += piece.length;
        }
        require(relayedClipboard == maximumClipboard.length, "Split WebSocket message length");

        byte[] webServerBytes = new byte[] {1, 1};
        bridge.forwardTargetData(ByteBuffer.wrap(webServerBytes));
        require(Arrays.equals(serverFrame(browser.getInputStream(), 2), webServerBytes),
            "WebSocket target DATA");
        browser.getOutputStream().write(maskedFrame(9, new byte[] {7}));
        require(Arrays.equals(serverFrame(browser.getInputStream(), 10), new byte[] {7}),
            "WebSocket ping/pong");
        browser.getOutputStream().write(maskedFrame(8, new byte[0]));
        require(serverFrame(browser.getInputStream(), 8).length == 0, "WebSocket close echo");
        record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_DETACH);
      }

      try (Socket viewer = new Socket(loopback, port)) {
        require(record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH).length == 0,
            "ATTACH record");

        byte[] clientBytes = "RFB 003.008\n".getBytes(StandardCharsets.US_ASCII);
        viewer.getOutputStream().write(clientBytes);
        byte[] relayed = record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_DATA);
        require(Arrays.equals(relayed, clientBytes), "Viewer DATA record");

        byte[] serverBytes = new byte[] {1, 1};
        bridge.forwardTargetData(ByteBuffer.wrap(serverBytes));
        InputStream input = viewer.getInputStream();
        require(Arrays.equals(input.readNBytes(serverBytes.length), serverBytes),
            "Target DATA delivery");
        viewer.shutdownOutput();
        require(record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_DETACH).length == 0,
            "DETACH record");
      }
      require(!bridge.join(100, TimeUnit.MILLISECONDS),
          "Viewer DETACH unexpectedly ended the persistent job");

      try (Socket nextViewer = new Socket(loopback, port)) {
        record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH);
        nextViewer.shutdownOutput();
        record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_DETACH);
      }
      bridge.forceStop();
      record(updates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_SHUTDOWN);
      bridge.forceStop();
      require(updates.poll(100, TimeUnit.MILLISECONDS) == null,
          "Job stop sent duplicate SHUTDOWN");
    } finally {
      bridge.targetTerminatedAndJoin();
    }
    require(bridge.join(100, TimeUnit.MILLISECONDS), "Bridge workers survived job stop");

    ArrayBlockingQueue<byte[]> stoppedUpdates = new ArrayBlockingQueue<>(8);
    int stoppedPort = freePort(loopback);
    VncBridgeJob stopped = new VncBridgeJob(
        new VncCommandConfiguration(stoppedPort, "127.0.0.1", 8, false, true),
        update -> stoppedUpdates.add(bytes(update)));
    stopped.bind();
    stopped.start();
    try (Socket ignored = new Socket(loopback, stoppedPort)) {
      record(stoppedUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH);
      stopped.forceStop();
      record(stoppedUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_SHUTDOWN);
      stopped.forceStop();
      require(stoppedUpdates.poll(100, TimeUnit.MILLISECONDS) == null,
          "forceStop sent DETACH or duplicate SHUTDOWN");
    }

    ArrayBlockingQueue<byte[]> pendingUpdates = new ArrayBlockingQueue<>(8);
    int pendingPort = freePort(loopback);
    VncBridgeJob pending = new VncBridgeJob(
        new VncCommandConfiguration(pendingPort, "127.0.0.1", 8, false, true),
        update -> pendingUpdates.add(bytes(update)));
    pending.bind();
    pending.start();
    try (Socket slowHttp = new Socket(loopback, pendingPort)) {
      slowHttp.getOutputStream().write("GET ".getBytes(StandardCharsets.US_ASCII));
      Thread.sleep(50);
      pending.forceStop();
      record(pendingUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_SHUTDOWN);
      require(pendingUpdates.poll(100, TimeUnit.MILLISECONDS) == null
          && pending.join(2, TimeUnit.SECONDS),
          "Job stop did not close an HTTP client awaiting upgrade");
    }

    ArrayBlockingQueue<byte[]> terminalUpdates = new ArrayBlockingQueue<>(8);
    int terminalPort = freePort(loopback);
    VncBridgeJob terminal = new VncBridgeJob(
        new VncCommandConfiguration(terminalPort, "127.0.0.1", 8, false, true),
        update -> terminalUpdates.add(bytes(update)));
    terminal.bind();
    terminal.start();
    try (Socket ignored = new Socket(loopback, terminalPort)) {
      record(terminalUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH);
      terminal.targetTerminatedAndJoin();
      terminal.forceStop();
      require(terminalUpdates.poll(100, TimeUnit.MILLISECONDS) == null,
          "Terminal cleanup sent a lifecycle update");
    }

    ArrayBlockingQueue<byte[]> failedAttachUpdates = new ArrayBlockingQueue<>(8);
    int failedAttachPort = freePort(loopback);
    VncBridgeJob failedAttach = new VncBridgeJob(
        new VncCommandConfiguration(failedAttachPort, "127.0.0.1", 8, false, true), update -> {
          byte[] encoded = bytes(update);
          failedAttachUpdates.add(encoded);
          if (encoded[0] == VncRelayCodec.TYPE_ATTACH) {
            throw new java.io.IOException("forced ATTACH failure");
          }
        });
    failedAttach.bind();
    failedAttach.start();
    try (Socket ignored = new Socket(loopback, failedAttachPort)) {
      record(failedAttachUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH);
      record(failedAttachUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_SHUTDOWN);
      require(failedAttach.join(2, TimeUnit.SECONDS), "ATTACH failure orphaned bridge work");
    }

    ArrayBlockingQueue<byte[]> failedDetachUpdates = new ArrayBlockingQueue<>(8);
    int failedDetachPort = freePort(loopback);
    VncBridgeJob failedDetach = new VncBridgeJob(
        new VncCommandConfiguration(failedDetachPort, "127.0.0.1", 8, false, true), update -> {
          byte[] encoded = bytes(update);
          failedDetachUpdates.add(encoded);
          if (encoded[0] == VncRelayCodec.TYPE_DETACH) {
            throw new java.io.IOException("forced DETACH failure");
          }
        });
    failedDetach.bind();
    failedDetach.start();
    try (Socket viewer = new Socket(loopback, failedDetachPort)) {
      record(failedDetachUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_ATTACH);
      viewer.shutdownOutput();
      record(failedDetachUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_DETACH);
      record(failedDetachUpdates.poll(2, TimeUnit.SECONDS), VncRelayCodec.TYPE_SHUTDOWN);
      require(failedDetach.join(2, TimeUnit.SECONDS), "DETACH failure orphaned bridge work");
    }
  }

  /** The header shows the escaped beacon user name and no logo or slogan. */
  private static void checkWebBrand() {
    String token = "abcdefghijklmnop0123456789";
    String named = new String(VncWebUi.page(token, " lab\\alice&<x>\"y\"' "),
        StandardCharsets.UTF_8);
    require(named.contains("<strong>lab\\alice&amp;&lt;x&gt;&quot;y&quot;&#39;</strong>"),
        "Beacon user is shown HTML-escaped in the header");
    require(!named.contains("<x>") && !named.contains("@@USER@@"),
        "Beacon user markup is not escaped");
    require(!named.contains("<img") && !named.contains("data:image/")
            && !named.contains("brand-logo") && !named.contains("brand-mark")
            && !named.contains("<small") && !named.contains("Private"),
        "Header still carries the removed logo or session text");
    require(named.contains("/vnc/" + token + "/ws"), "Token is not substituted");
    // Pasting sets the target clipboard, sends Ctrl+V, then clears it.
    require(named.contains("pasteClipboard(clip.value)") && named.contains("pasteClipboard(text)")
            && named.contains("be32(0xffe3)") && named.contains("setTimeout(()=>sendClipboard(''),800)"),
        "Clipboard paste does not type and clear the target clipboard");
    String blank = new String(VncWebUi.page(token, "  "), StandardCharsets.UTF_8);
    require(blank.contains("<strong>Beacon</strong>"), "Blank beacon user falls back to the label");
    expectIllegal(() -> VncWebUi.page("short", "alice"));
  }

  private static int freePort(InetAddress loopback) throws Exception {
    try (ServerSocket probe = new ServerSocket(0, 1, loopback)) {
      return probe.getLocalPort();
    }
  }

  private static String readHttpHeader(InputStream input) throws Exception {
    byte[] bytes = new byte[4096];
    int length = 0;
    int matched = 0;
    while (length < bytes.length && matched != 4) {
      int value = input.read();
      require(value >= 0, "Truncated HTTP response");
      bytes[length++] = (byte) value;
      matched = switch (matched) {
        case 0 -> value == '\r' ? 1 : 0;
        case 1 -> value == '\n' ? 2 : 0;
        case 2 -> value == '\r' ? 3 : 0;
        default -> value == '\n' ? 4 : 0;
      };
    }
    require(matched == 4, "Oversized HTTP response header");
    return new String(bytes, 0, length, StandardCharsets.US_ASCII);
  }

  private static byte[] maskedFrame(int opcode, byte[] payload) {
    requireUnchecked(payload.length <= VncWebSocket.MAX_MESSAGE_BYTES, "Test frame is too large");
    int header = payload.length <= 125 ? 2 : payload.length <= 65535 ? 4 : 10;
    byte[] result = new byte[header + 4 + payload.length];
    result[0] = (byte) (0x80 | opcode);
    if (header == 2) {
      result[1] = (byte) (0x80 | payload.length);
    } else if (header == 4) {
      result[1] = (byte) (0x80 | 126);
      result[2] = (byte) (payload.length >>> 8);
      result[3] = (byte) payload.length;
    } else {
      result[1] = (byte) (0x80 | 127);
      long length = payload.length;
      for (int index = 0; index < 8; index++) {
        result[2 + index] = (byte) (length >>> (56 - index * 8));
      }
    }
    byte[] mask = new byte[] {1, 2, 3, 4};
    System.arraycopy(mask, 0, result, header, mask.length);
    for (int index = 0; index < payload.length; index++) {
      result[header + 4 + index] = (byte) (payload[index] ^ mask[index & 3]);
    }
    return result;
  }

  private static byte[] serverFrame(InputStream input, int expectedOpcode) throws Exception {
    int first = input.read();
    int second = input.read();
    require(first >= 0 && second >= 0 && (first & 0x80) != 0
        && (first & 0x0f) == expectedOpcode && (second & 0x80) == 0,
        "Invalid server WebSocket frame");
    int length = second & 0x7f;
    if (length == 126) {
      length = (input.read() << 8) | input.read();
    }
    require(length >= 0 && length <= VncRelayCodec.MAX_PAYLOAD_BYTES,
        "Invalid server WebSocket length");
    return input.readNBytes(length);
  }

  private static void requireUnchecked(boolean condition, String message) {
    if (!condition) throw new AssertionError(message);
  }

  private static VncCommandConfiguration parse(String text) throws ValidationException {
    JsonConfiguration configuration = () -> text;
    return VncCommandConfiguration.fromConfiguration(configuration);
  }

  private static byte[] record(byte[] encoded, int expectedType) throws Exception {
    require(encoded != null, "Timed out waiting for relay record");
    List<byte[]> values = new ArrayList<>();
    new VncRelayCodec().accept(ByteBuffer.wrap(encoded), true, (type, value) -> {
      require(type == expectedType, "Unexpected relay type " + type);
      values.add(bytes(value));
    });
    require(values.size() == 1, "Expected one relay record");
    return values.getFirst();
  }

  private static void expectValidation(String text) throws Exception {
    try {
      parse(text);
      throw new AssertionError("Accepted invalid JSON: " + text);
    } catch (ValidationException expected) {
      // Expected.
    }
  }

  private static void expectSerialization(Checked operation) throws Exception {
    try {
      operation.run();
      throw new AssertionError("Accepted a malformed relay stream");
    } catch (SerializationException expected) {
      // Expected.
    }
  }

  private static void expectIllegal(Checked operation) {
    try {
      operation.run();
    } catch (IllegalArgumentException expected) {
      return;
    } catch (Exception error) {
      throw new AssertionError("Unexpected exception for an invalid page request", error);
    }
    throw new AssertionError("Accepted an invalid web capability token");
  }

  private static byte[] bytes(ByteBuffer input) {
    byte[] bytes = new byte[input.remaining()];
    input.asReadOnlyBuffer().get(bytes);
    return bytes;
  }

  private static void require(boolean value, String message) {
    if (!value) {
      throw new AssertionError(message);
    }
  }

  @FunctionalInterface
  private interface Checked {
    void run() throws Exception;
  }
}
