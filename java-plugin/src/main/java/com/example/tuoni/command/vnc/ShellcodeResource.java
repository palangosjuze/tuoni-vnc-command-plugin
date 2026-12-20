package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.common.exceptions.SerializationException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.CharBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;

/** Loads packaged execunits and patches the Windows pipe-name placeholder. */
final class ShellcodeResource {

  private static final byte[] PIPE_PLACEHOLDER =
      "QQQWWWEEE".getBytes(StandardCharsets.US_ASCII);

  private ShellcodeResource() {}

  static ByteBuffer loadNativeShellcode(Class<?> owner, String resourcePath, String pipeName)
      throws SerializationException {
    if (pipeName == null) {
      throw new SerializationException("Pipe name is missing");
    }
    byte[] pipeBytes;
    try {
      ByteBuffer encoded = StandardCharsets.US_ASCII.newEncoder()
          .onMalformedInput(CodingErrorAction.REPORT)
          .onUnmappableCharacter(CodingErrorAction.REPORT)
          .encode(CharBuffer.wrap(pipeName));
      pipeBytes = new byte[encoded.remaining()];
      encoded.get(pipeBytes);
    } catch (CharacterCodingException error) {
      throw new SerializationException("Native shellcode pipe name must be ASCII", error);
    }
    if (pipeBytes.length != PIPE_PLACEHOLDER.length) {
      throw new SerializationException("Native shellcode pipe name must be exactly 9 ASCII bytes");
    }

    ByteBuffer payload = read(owner, resourcePath);
    byte[] shellcode = payload.array();
    int markerCount = 0;
    int markerOffset = -1;
    for (int offset = indexOf(shellcode, PIPE_PLACEHOLDER, 0);
        offset >= 0;
        offset = indexOf(shellcode, PIPE_PLACEHOLDER, offset + PIPE_PLACEHOLDER.length)) {
      markerOffset = offset;
      markerCount++;
    }
    if (markerCount != 1) {
      throw new SerializationException("Expected exactly one ASCII pipe-name placeholder in "
          + resourcePath + ", found " + markerCount);
    }
    System.arraycopy(pipeBytes, 0, shellcode, markerOffset, pipeBytes.length);
    return payload;
  }

  /** Managed assemblies and native libraries are passed to their loaders unchanged. */
  static ByteBuffer read(Class<?> owner, String resourcePath) throws SerializationException {
    try (InputStream resource = owner.getResourceAsStream(resourcePath)) {
      if (resource == null) {
        throw new SerializationException("Missing execunit resource: " + resourcePath);
      }
      byte[] bytes = resource.readAllBytes();
      if (bytes.length == 0) {
        throw new SerializationException("Empty execunit resource: " + resourcePath);
      }
      return ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    } catch (IOException e) {
      throw new SerializationException("Failed to read execunit resource: " + resourcePath, e);
    }
  }

  static String dllEntrypoint(Class<?> owner, String resourcePath) throws SerializationException {
    String entrypoint = StandardCharsets.UTF_8.decode(read(owner, resourcePath + "_method"))
        .toString().trim();
    if (!entrypoint.matches("[A-Za-z_][A-Za-z0-9_.]*::[A-Za-z_][A-Za-z0-9_]*")) {
      throw new SerializationException("Invalid DLL entrypoint for " + resourcePath);
    }
    return entrypoint;
  }

  private static int indexOf(byte[] bytes, byte[] sought, int start) {
    for (int i = start; i <= bytes.length - sought.length; i++) {
      int j = 0;
      while (j < sought.length && bytes[i + j] == sought[j]) {
        j++;
      }
      if (j == sought.length) {
        return i;
      }
    }
    return -1;
  }
}
