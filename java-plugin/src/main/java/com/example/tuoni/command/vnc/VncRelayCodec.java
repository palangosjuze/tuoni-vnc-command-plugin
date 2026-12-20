package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.common.exceptions.SerializationException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Incremental codec for the command's bounded inner relay records. */
final class VncRelayCodec {
  static final int TYPE_ATTACH = 1;
  static final int TYPE_DATA = 2;
  static final int TYPE_DETACH = 3;
  static final int TYPE_NOTICE = 4;
  static final int TYPE_SHUTDOWN = 5;
  static final int HEADER_BYTES = 5;
  static final int MAX_PAYLOAD_BYTES = 256 * 1024;
  static final int MAX_INPUT_BYTES = 16 * 1024 * 1024;

  @FunctionalInterface
  interface RecordConsumer {
    void accept(int type, ByteBuffer payload) throws SerializationException;
  }

  private byte[] pending = new byte[HEADER_BYTES + MAX_PAYLOAD_BYTES];
  private int pendingLength;
  private int pendingTarget = HEADER_BYTES;
  private boolean finished;

  static ByteBuffer encode(int type, ByteBuffer payload) {
    ByteBuffer input = payload == null ? ByteBuffer.allocate(0) : payload.asReadOnlyBuffer();
    int length = input.remaining();
    if (!knownType(type)) {
      throw new IllegalArgumentException("Unknown VNC relay record type: " + type);
    }
    if (length > MAX_PAYLOAD_BYTES) {
      throw new IllegalArgumentException("VNC relay record exceeds 262144 bytes");
    }
    if ((type == TYPE_ATTACH || type == TYPE_DETACH || type == TYPE_SHUTDOWN) && length != 0) {
      throw new IllegalArgumentException("VNC relay control records must be empty");
    }
    return ByteBuffer.allocate(HEADER_BYTES + length).order(ByteOrder.LITTLE_ENDIAN)
        .put((byte) type).putInt(length).put(input).flip();
  }

  synchronized void accept(ByteBuffer source, boolean isFinal, RecordConsumer consumer)
      throws SerializationException {
    if (finished) {
      throw new SerializationException("VNC result stream is already finished");
    }
    ByteBuffer input = source.asReadOnlyBuffer().order(ByteOrder.LITTLE_ENDIAN);
    if (input.remaining() > MAX_INPUT_BYTES) {
      discard();
      throw new SerializationException("VNC result delivery exceeds 16777216 bytes");
    }

    try {
      while (input.hasRemaining()) {
        if (pendingLength != 0) {
          int take = Math.min(input.remaining(), pendingTarget - pendingLength);
          input.get(pending, pendingLength, take);
          pendingLength += take;
          if (pendingLength == HEADER_BYTES && pendingTarget == HEADER_BYTES) {
            pendingTarget = checkedRecordSize(ByteBuffer.wrap(pending, 0, HEADER_BYTES)
                .order(ByteOrder.LITTLE_ENDIAN));
          }
          if (pendingLength == pendingTarget) {
            deliver(ByteBuffer.wrap(pending, 0, pendingTarget).order(ByteOrder.LITTLE_ENDIAN),
                consumer);
            pendingLength = 0;
            pendingTarget = HEADER_BYTES;
          }
          continue;
        }

        int recordStart = input.position();
        if (input.remaining() < HEADER_BYTES) {
          pendingLength = input.remaining();
          input.get(pending, 0, pendingLength);
          break;
        }
        int recordSize = checkedRecordSize(input);
        input.position(recordStart);
        if (input.remaining() < recordSize) {
          pendingLength = input.remaining();
          pendingTarget = recordSize;
          input.get(pending, 0, pendingLength);
          break;
        }
        ByteBuffer record = input.slice().order(ByteOrder.LITTLE_ENDIAN);
        record.limit(recordSize);
        deliver(record, consumer);
        input.position(recordStart + recordSize);
      }
      if (isFinal) {
        if (pendingLength != 0) {
          throw new SerializationException("Truncated VNC relay record at final result");
        }
        finished = true;
      }
    } catch (SerializationException | RuntimeException error) {
      discard();
      if (error instanceof SerializationException serializationError) {
        throw serializationError;
      }
      throw new SerializationException("Malformed VNC relay record", error);
    }
  }

  synchronized void discard() {
    pendingLength = 0;
    pendingTarget = HEADER_BYTES;
    pending = new byte[0];
    finished = true;
  }

  private static int checkedRecordSize(ByteBuffer recordHeader) throws SerializationException {
    int type = Byte.toUnsignedInt(recordHeader.get());
    if (!knownType(type)) {
      throw new SerializationException("Unknown VNC relay record type: " + type);
    }
    long payloadLength = Integer.toUnsignedLong(recordHeader.getInt());
    if (payloadLength > MAX_PAYLOAD_BYTES) {
      throw new SerializationException("VNC relay record exceeds 262144 bytes");
    }
    if ((type == TYPE_ATTACH || type == TYPE_DETACH || type == TYPE_SHUTDOWN)
        && payloadLength != 0) {
      throw new SerializationException("VNC relay control record must be empty");
    }
    return HEADER_BYTES + (int) payloadLength;
  }

  private static void deliver(ByteBuffer record, RecordConsumer consumer)
      throws SerializationException {
    int type = Byte.toUnsignedInt(record.get());
    int length = record.getInt();
    ByteBuffer payload = record.slice().asReadOnlyBuffer();
    payload.limit(length);
    consumer.accept(type, payload);
  }

  private static boolean knownType(int type) {
    return type >= TYPE_ATTACH && type <= TYPE_SHUTDOWN;
  }
}
