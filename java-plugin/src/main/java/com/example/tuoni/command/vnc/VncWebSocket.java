package com.example.tuoni.command.vnc;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Base64;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

/** Bounded HTTP/RFC6455 adapter for the Job-owned VNC socket. */
final class VncWebSocket {
  // RFB ClientCutText carries an eight-byte header in addition to its bounded
  // 262144-byte text. Java splits a WebSocket message at the FastTrack boundary.
  static final int MAX_MESSAGE_BYTES = VncRelayCodec.MAX_PAYLOAD_BYTES + 8;
  private static final int SNIFF_TIMEOUT_MILLISECONDS = 400;
  private static final int HTTP_TIMEOUT_MILLISECONDS = 3000;
  private static final int MAX_HTTP_HEADER_BYTES = 16 * 1024;
  private static final byte[] GET_PREFIX = "GET ".getBytes(StandardCharsets.US_ASCII);
  private static final String WEBSOCKET_MAGIC = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

  enum Kind { RAW, WEB_SOCKET, HTTP_COMPLETE }

  record Client(Kind kind, InputStream input) {}

  @FunctionalInterface
  interface DataSink {
    void accept(byte[] bytes) throws Exception;
  }

  private VncWebSocket() {}

  static Client negotiate(Socket socket, String token, String beaconUser) throws IOException {
    InputStream input = socket.getInputStream();
    byte[] prefix = new byte[GET_PREFIX.length];
    int count = 0;
    socket.setSoTimeout(SNIFF_TIMEOUT_MILLISECONDS);
    try {
      while (count < prefix.length) {
        int received = input.read(prefix, count, prefix.length - count);
        if (received < 0) {
          return new Client(Kind.HTTP_COMPLETE, null);
        }
        count += received;
        if (!matchesPrefix(prefix, count)) {
          break;
        }
      }
    } catch (SocketTimeoutException ignored) {
      // Raw RFB is server-first, so no client bytes inside this bounded window
      // selects the existing raw transport.
    } finally {
      socket.setSoTimeout(0);
    }

    if (count == GET_PREFIX.length && matchesPrefix(prefix, count)) {
      return negotiateHttp(socket, input, prefix, token, beaconUser);
    }
    if (count != 0) {
      // RFB 3.8 is server-first, so a conforming raw viewer sends no bytes
      // before ATTACH. Keep HTTP probes, TLS ClientHello, and abandoned
      // requests local instead of forwarding them into the target parser.
      return new Client(Kind.HTTP_COMPLETE, null);
    }
    return new Client(Kind.RAW, input);
  }

  static boolean readMessages(
      InputStream input, OutputStream output, Object outputLock, DataSink dataSink)
      throws Exception {
    ByteArrayOutputStream fragmented = null;
    while (true) {
      int first = input.read();
      if (first < 0) {
        return false;
      }
      int second = readByte(input);
      boolean finalFrame = (first & 0x80) != 0;
      boolean masked = (second & 0x80) != 0;
      int opcode = first & 0x0f;
      boolean control = (opcode & 0x08) != 0;
      if ((first & 0x70) != 0 || !masked || (control && !finalFrame)) {
        throw new IOException("Invalid WebSocket flags");
      }

      long length = second & 0x7f;
      if (length == 126) {
        length = readUnsigned(input, 2);
        if (length < 126) {
          throw new IOException("Non-minimal WebSocket length");
        }
      } else if (length == 127) {
        length = readUnsigned(input, 8);
        if (length < 65536) {
          throw new IOException("Non-minimal WebSocket length");
        }
      }
      if (length > MAX_MESSAGE_BYTES || (control && length > 125)) {
        throw new IOException("WebSocket frame exceeded its bound");
      }

      byte[] mask = readBytes(input, 4);
      byte[] payload = readBytes(input, (int) length);
      for (int index = 0; index < payload.length; index++) {
        payload[index] ^= mask[index & 3];
      }

      if (opcode == 8) {
        if (payload.length == 1) {
          throw new IOException("Invalid WebSocket close payload");
        }
        synchronized (outputLock) {
          writeFrame(output, 8, payload);
          output.flush();
        }
        return false;
      }
      if (opcode == 9) {
        synchronized (outputLock) {
          writeFrame(output, 10, payload);
          output.flush();
        }
        continue;
      }
      if (opcode == 10) {
        continue;
      }
      if (opcode == 1 || (opcode != 0 && opcode != 2)) {
        throw new IOException("Only binary WebSocket data is supported");
      }

      if (opcode == 2) {
        if (fragmented != null) {
          throw new IOException("Nested WebSocket message");
        }
        if (finalFrame) {
          if (payload.length != 0) {
            dataSink.accept(payload);
          }
        } else {
          fragmented = new ByteArrayOutputStream(Math.max(32, payload.length));
          fragmented.writeBytes(payload);
        }
      } else {
        if (fragmented == null) {
          throw new IOException("Unexpected WebSocket continuation");
        }
        if (payload.length > MAX_MESSAGE_BYTES - fragmented.size()) {
          throw new IOException("Fragmented WebSocket message exceeded its bound");
        }
        fragmented.writeBytes(payload);
        if (finalFrame) {
          byte[] message = fragmented.toByteArray();
          fragmented = null;
          if (message.length != 0) {
            dataSink.accept(message);
          }
        }
      }
    }
  }

  static void writeBinary(OutputStream output, byte[] bytes) throws IOException {
    writeFrame(output, 2, bytes);
  }

  private static Client negotiateHttp(
      Socket socket, InputStream input, byte[] prefix, String token, String beaconUser)
      throws IOException {
    socket.setSoTimeout(HTTP_TIMEOUT_MILLISECONDS);
    byte[] header;
    try {
      header = readHttpHeader(input, prefix);
    } catch (SocketTimeoutException error) {
      return new Client(Kind.HTTP_COMPLETE, null);
    } finally {
      socket.setSoTimeout(0);
    }

    HttpRequest request = parseRequest(header);
    if (request == null) {
      writeHttpResponse(socket.getOutputStream(), "400 Bad Request", "text/plain; charset=utf-8",
          "Bad request\n".getBytes(StandardCharsets.UTF_8));
      return new Client(Kind.HTTP_COMPLETE, null);
    }

    String pagePath = "/vnc/" + token + "/";
    String socketPath = pagePath + "ws";
    if (request.path().equals("/") || request.path().equals(pagePath)) {
      writeHttpResponse(socket.getOutputStream(), "200 OK", "text/html; charset=utf-8",
          VncWebUi.page(token, beaconUser));
      return new Client(Kind.HTTP_COMPLETE, null);
    }
    if (!request.path().equals(socketPath) || !upgradeWebSocket(socket, request)) {
      writeHttpResponse(socket.getOutputStream(), "404 Not Found", "text/plain; charset=utf-8",
          "Not found\n".getBytes(StandardCharsets.UTF_8));
      return new Client(Kind.HTTP_COMPLETE, null);
    }
    return new Client(Kind.WEB_SOCKET, input);
  }

  private static byte[] readHttpHeader(InputStream input, byte[] prefix) throws IOException {
    ByteArrayOutputStream output = new ByteArrayOutputStream(512);
    output.write(prefix);
    int matched = 0;
    while (output.size() < MAX_HTTP_HEADER_BYTES) {
      int value = input.read();
      if (value < 0) {
        throw new IOException("Truncated HTTP request");
      }
      if (value != '\r' && value != '\n' && value != '\t'
          && (value < 0x20 || value > 0x7e)) {
        throw new IOException("Invalid HTTP header byte");
      }
      output.write(value);
      matched = switch (matched) {
        case 0 -> value == '\r' ? 1 : 0;
        case 1 -> value == '\n' ? 2 : (value == '\r' ? 1 : 0);
        case 2 -> value == '\r' ? 3 : 0;
        default -> value == '\n' ? 4 : (value == '\r' ? 1 : 0);
      };
      if (matched == 4) {
        return output.toByteArray();
      }
    }
    throw new IOException("HTTP header exceeded its bound");
  }

  private static HttpRequest parseRequest(byte[] header) {
    String text = new String(header, StandardCharsets.US_ASCII);
    String[] lines = text.split("\\r\\n", -1);
    String[] start = lines[0].split(" ", -1);
    if (start.length != 3 || !start[0].equals("GET") || start[1].isEmpty()
        || !(start[2].equals("HTTP/1.1") || start[2].equals("HTTP/1.0"))) {
      return null;
    }
    Map<String, String> fields = new HashMap<>();
    for (int index = 1; index < lines.length && !lines[index].isEmpty(); index++) {
      int colon = lines[index].indexOf(':');
      if (colon < 1) {
        return null;
      }
      String name = lines[index].substring(0, colon).toLowerCase(Locale.ROOT);
      String value = lines[index].substring(colon + 1).trim();
      if (name.isEmpty() || value.isEmpty() || fields.putIfAbsent(name, value) != null) {
        return null;
      }
    }
    return new HttpRequest(start[1], fields);
  }

  private static boolean upgradeWebSocket(Socket socket, HttpRequest request) throws IOException {
    String upgrade = request.fields().get("upgrade");
    String connection = request.fields().get("connection");
    String version = request.fields().get("sec-websocket-version");
    String key = request.fields().get("sec-websocket-key");
    String host = request.fields().get("host");
    String origin = request.fields().get("origin");
    if (upgrade == null || !upgrade.equalsIgnoreCase("websocket")
        || connection == null || !hasToken(connection, "upgrade")
        || !"13".equals(version) || !validKey(key) || host == null
        || origin == null || !(origin.equalsIgnoreCase("http://" + host)
            || origin.equalsIgnoreCase("https://" + host))) {
      return false;
    }
    final byte[] digest;
    try {
      MessageDigest sha1 = MessageDigest.getInstance("SHA-1");
      digest = sha1.digest((key + WEBSOCKET_MAGIC).getBytes(StandardCharsets.US_ASCII));
    } catch (NoSuchAlgorithmException impossible) {
      throw new IOException("SHA-1 is unavailable", impossible);
    }
    String response = "HTTP/1.1 101 Switching Protocols\r\n"
        + "Upgrade: websocket\r\n"
        + "Connection: Upgrade\r\n"
        + "Sec-WebSocket-Accept: " + Base64.getEncoder().encodeToString(digest) + "\r\n"
        + "Cache-Control: no-store\r\n\r\n";
    OutputStream output = socket.getOutputStream();
    output.write(response.getBytes(StandardCharsets.US_ASCII));
    output.flush();
    return true;
  }

  private static boolean validKey(String key) {
    if (key == null || key.length() > 128) {
      return false;
    }
    try {
      return Base64.getDecoder().decode(key).length == 16;
    } catch (IllegalArgumentException error) {
      return false;
    }
  }

  private static void writeHttpResponse(
      OutputStream output, String status, String contentType, byte[] body) throws IOException {
    String header = "HTTP/1.1 " + status + "\r\n"
        + "Content-Type: " + contentType + "\r\n"
        + "Content-Length: " + body.length + "\r\n"
        + "Cache-Control: no-store\r\n"
        + "X-Content-Type-Options: nosniff\r\n"
        + "Content-Security-Policy: default-src 'none'; script-src 'unsafe-inline'; "
        + "style-src 'unsafe-inline'; connect-src 'self' ws: wss:; frame-ancestors 'none'\r\n"
        + "Connection: close\r\n\r\n";
    output.write(header.getBytes(StandardCharsets.US_ASCII));
    output.write(body);
    output.flush();
  }

  private static boolean hasToken(String value, String sought) {
    for (String token : value.split(",")) {
      if (token.trim().equalsIgnoreCase(sought)) {
        return true;
      }
    }
    return false;
  }

  private static boolean matchesPrefix(byte[] bytes, int length) {
    for (int index = 0; index < length; index++) {
      if (bytes[index] != GET_PREFIX[index]) {
        return false;
      }
    }
    return true;
  }

  private static int readByte(InputStream input) throws IOException {
    int value = input.read();
    if (value < 0) {
      throw new IOException("Truncated WebSocket frame");
    }
    return value;
  }

  private static long readUnsigned(InputStream input, int count) throws IOException {
    long value = 0;
    for (int index = 0; index < count; index++) {
      int next = readByte(input);
      if (index == 0 && count == 8 && (next & 0x80) != 0) {
        throw new IOException("Invalid WebSocket length");
      }
      value = (value << 8) | next;
    }
    return value;
  }

  private static byte[] readBytes(InputStream input, int count) throws IOException {
    byte[] bytes = new byte[count];
    int offset = 0;
    while (offset < count) {
      int read = input.read(bytes, offset, count - offset);
      if (read < 0) {
        throw new IOException("Truncated WebSocket frame");
      }
      offset += read;
    }
    return bytes;
  }

  private static void writeFrame(OutputStream output, int opcode, byte[] payload)
      throws IOException {
    output.write(0x80 | opcode);
    if (payload.length <= 125) {
      output.write(payload.length);
    } else if (payload.length <= 65535) {
      output.write(126);
      output.write(payload.length >>> 8);
      output.write(payload.length);
    } else {
      output.write(127);
      long length = payload.length;
      for (int shift = 56; shift >= 0; shift -= 8) {
        output.write((int) (length >>> shift));
      }
    }
    output.write(payload);
  }

  private record HttpRequest(String path, Map<String, String> fields) {}
}
