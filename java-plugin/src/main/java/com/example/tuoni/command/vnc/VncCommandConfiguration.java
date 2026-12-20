package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.common.configuration.Configuration;
import com.shelldot.tuoni.plugin.sdk.common.configuration.JsonConfiguration;
import com.shelldot.tuoni.plugin.sdk.common.configuration.MultipartConfiguration;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.ValidationException;
import com.shelldot.tuoni.plugin.sdk.common.validation.ValidationViolation;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.CharBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.List;
import tools.jackson.core.JacksonException;
import tools.jackson.core.StreamReadFeature;
import tools.jackson.databind.DeserializationFeature;
import tools.jackson.databind.JsonNode;
import tools.jackson.databind.json.JsonMapper;

/** Immutable, fully-defaulted VNC command configuration and native-payload codec. */
record VncCommandConfiguration(
    int port,
    String bindAddress,
    int maxFps,
    boolean viewOnly,
    boolean clipboard) {

  static final int PROTOCOL_VERSION = 1;
  static final int MAX_BIND_ADDRESS_BYTES = 255;

  private static final JsonMapper JSON = JsonMapper.builder()
      .enable(StreamReadFeature.STRICT_DUPLICATE_DETECTION)
      .enable(DeserializationFeature.FAIL_ON_TRAILING_TOKENS)
      .build();

  VncCommandConfiguration {
    if (port < 1 || port > 65535) {
      throw new IllegalArgumentException("port outside 1..65535");
    }
    if (bindAddress == null || bindAddress.isEmpty()) {
      throw new IllegalArgumentException("bindAddress is empty");
    }
    if (maxFps < 1 || maxFps > 30) {
      throw new IllegalArgumentException("maxFps outside 1..30");
    }
  }

  static VncCommandConfiguration fromConfiguration(Configuration raw)
      throws ValidationException {
    final JsonConfiguration json;
    if (raw instanceof JsonConfiguration value) {
      json = value;
    } else if (raw instanceof MultipartConfiguration multipart) {
      if (!multipart.files().isEmpty()) {
        throw invalid("files", "File uploads are not supported");
      }
      json = multipart.jsonConfiguration();
    } else {
      throw invalid("configuration", "Expected a JSON object");
    }

    String jsonText = json == null ? null : json.toJSON();
    if (jsonText == null) {
      throw invalid("configuration", "Expected a JSON object");
    }

    final JsonNode root;
    try {
      root = JSON.readTree(jsonText);
    } catch (JacksonException error) {
      throw new ValidationException("Malformed VNC configuration JSON", error, List.of(
          new ValidationViolation("configuration", "Must contain one valid JSON object",
              ValidationViolation.ViolationType.ERROR)));
    }
    if (root == null || !root.isObject()) {
      throw invalid("configuration", "Expected a JSON object");
    }

    for (String name : root.propertyNames()) {
      if (!name.equals("port") && !name.equals("bindAddress") && !name.equals("maxFps")
          && !name.equals("viewOnly") && !name.equals("clipboard")) {
        throw invalid(name, "Unknown field");
      }
    }

    int port = requiredInteger(root.get("port"), "port", 1, 65535);
    String bindAddress = optionalString(root.get("bindAddress"), "bindAddress", "0.0.0.0");
    byte[] addressBytes = strictUtf8(bindAddress, "bindAddress");
    if (addressBytes.length < 1 || addressBytes.length > MAX_BIND_ADDRESS_BYTES) {
      throw invalid("bindAddress", "Must encode to 1..255 UTF-8 bytes");
    }
    if (bindAddress.indexOf('\0') >= 0 || bindAddress.charAt(0) == '\ufeff') {
      throw invalid("bindAddress", "NUL and a leading BOM are not permitted");
    }

    int maxFps = optionalInteger(root.get("maxFps"), "maxFps", 8, 1, 30);
    boolean viewOnly = optionalBoolean(root.get("viewOnly"), "viewOnly", false);
    boolean clipboard = optionalBoolean(root.get("clipboard"), "clipboard", true);
    return new VncCommandConfiguration(port, bindAddress, maxFps, viewOnly, clipboard);
  }

  ByteBuffer toPayload() {
    byte[] address = bindAddress.getBytes(StandardCharsets.UTF_8);
    int flags = (viewOnly ? 0 : 0x01) | (clipboard ? 0x02 : 0);
    return ByteBuffer.allocate(8 + address.length).order(ByteOrder.LITTLE_ENDIAN)
        .put((byte) PROTOCOL_VERSION)
        .put((byte) flags)
        .put((byte) maxFps)
        .put((byte) 0)
        .putShort((short) port)
        .putShort((short) address.length)
        .put(address)
        .flip();
  }

  private static int requiredInteger(JsonNode value, String field, int minimum, int maximum)
      throws ValidationException {
    if (value == null || !value.isIntegralNumber() || !value.canConvertToInt()
        || value.intValue() < minimum || value.intValue() > maximum) {
      throw invalid(field, "Required integer between " + minimum + " and " + maximum);
    }
    return value.intValue();
  }

  private static int optionalInteger(
      JsonNode value, String field, int defaultValue, int minimum, int maximum)
      throws ValidationException {
    if (value == null) {
      return defaultValue;
    }
    if (!value.isIntegralNumber() || !value.canConvertToInt()
        || value.intValue() < minimum || value.intValue() > maximum) {
      throw invalid(field, "Expected an integer between " + minimum + " and " + maximum);
    }
    return value.intValue();
  }

  private static boolean optionalBoolean(JsonNode value, String field, boolean defaultValue)
      throws ValidationException {
    if (value == null) {
      return defaultValue;
    }
    if (!value.isBoolean()) {
      throw invalid(field, "Expected a boolean");
    }
    return value.booleanValue();
  }

  private static String optionalString(JsonNode value, String field, String defaultValue)
      throws ValidationException {
    if (value == null) {
      return defaultValue;
    }
    if (!value.isTextual()) {
      throw invalid(field, "Expected a string");
    }
    return value.textValue();
  }

  private static byte[] strictUtf8(String value, String field) throws ValidationException {
    try {
      ByteBuffer encoded = StandardCharsets.UTF_8.newEncoder()
          .onMalformedInput(CodingErrorAction.REPORT)
          .onUnmappableCharacter(CodingErrorAction.REPORT)
          .encode(CharBuffer.wrap(value));
      byte[] bytes = new byte[encoded.remaining()];
      encoded.get(bytes);
      return bytes;
    } catch (CharacterCodingException error) {
      throw new ValidationException("Invalid VNC configuration", error, List.of(
          new ValidationViolation(field, "Must be valid UTF-8 text",
              ValidationViolation.ViolationType.ERROR)));
    }
  }

  private static ValidationException invalid(String field, String message) {
    return new ValidationException("Invalid VNC configuration", List.of(
        new ValidationViolation(field, message, ValidationViolation.ViolationType.ERROR)));
  }
}
