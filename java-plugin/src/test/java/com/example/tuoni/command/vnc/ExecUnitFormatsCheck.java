package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.command.ExecUnit;
import com.shelldot.tuoni.plugin.sdk.command.ExecUnitType;
import com.shelldot.tuoni.plugin.sdk.common.*;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.SerializationException;
import com.shelldot.tuoni.plugin.sdk.payload.PayloadType;
import java.lang.reflect.Proxy;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.Set;

/** Runs in the Docker Java build against the freshly compiled execution resources.
 * Does not load native code or establish host IPC/lifecycle correctness. */
public final class ExecUnitFormatsCheck {
  private static final VncCommandConfiguration PARSED = new VncCommandConfiguration(
      5901, "127.0.0.1", 8, false, true);
  private static final byte[] CONFIG = new byte[] {
      1, 3, 8, 0, 0x0d, 0x17, 9, 0,
      '1', '2', '7', '.', '0', '.', '0', '.', '1'
  };

  public static void main(String[] args) throws Exception {
    require(ExecUnitFormatsCheck.class.getResource("/command-vnc.native32_shellcode_input_dll") == null,
        "Internal x86 Donut input DLL was packaged");
    require(ExecUnitFormatsCheck.class.getResource("/command-vnc.native64_shellcode_input_dll") == null,
        "Internal x64 Donut input DLL was packaged");
    for (String name : new String[] {"command"}) {
      for (OperatingSystem os : OperatingSystem.values()) {
        for (Architecture arch : Architecture.values()) {
          Set<ExecUnitType> expected = os == OperatingSystem.WINDOWS
                  && (arch == Architecture.X86 || arch == Architecture.X64)
              ? Set.of(ExecUnitType.SHELLCODE_NATIVE, ExecUnitType.DOTNET_DLL,
                  ExecUnitType.DOTNET_EXE, ExecUnitType.NATIVE_LIB)
              : os == OperatingSystem.LINUX && arch == Architecture.X64
                  ? Set.of(ExecUnitType.NATIVE_LIB) : Set.of();
          require(supported(os, arch).equals(expected), "Supported formats: " + os + "/" + arch);
          if (os == OperatingSystem.LINUX && arch == Architecture.X64) {
            // An agent that advertises no exec-unit capability receives the ELF
            // library through the legacy shellcode form: unpatched bytes.
            ShellCodeWithConf legacy = new VncCommand(agent(os, arch), PARSED)
                .generateShellCode("TESTPIPE1", metadata(os, arch));
            require(Arrays.equals(resource("/command-vnc-linux.native64_so"),
                    bytes(legacy.shellCodeBuffer())),
                "Legacy Linux delivery must carry the exec-unit library unpatched");
            require(Arrays.equals(CONFIG, bytes(legacy.configurationBuffer()))
                && legacy.configurationBuffer().position() == 0,
                "Legacy Linux configuration changed");
            require(legacy.ipcType() == PluginIpcType.NAMED_PIPE, "Legacy Linux IPC type");
          } else if (expected.isEmpty()) {
            try {
              new VncCommand(agent(os, arch), PARSED).generateShellCode(
                  "TESTPIPE1", metadata(os, arch));
              throw new AssertionError("Accepted legacy delivery for " + os + "/" + arch);
            } catch (SerializationException expectedFailure) {
              // No artifact exists for this platform.
            }
          }
          for (ExecUnitType type : ExecUnitType.values()) {
            if (!expected.contains(type)) {
              try {
                generate(name, os, arch, type, "TESTPIPE1");
                throw new AssertionError("Accepted unsupported " + os + "/" + arch + "/" + type);
              } catch (SerializationException expectedFailure) {
                // Reject the combination before accessing an unrelated resource.
              }
              continue;
            }
            // Managed formats must allow pipe names longer than the shellcode marker.
            String pipe = type == ExecUnitType.SHELLCODE_NATIVE ? "TESTPIPE1" : "a-long-managed-pipe-name";
            ExecUnit unit = generate(name, os, arch, type, pipe);
            require(unit.type() == type && unit.ipcType() == PluginIpcType.NAMED_PIPE, "Execunit metadata");
            require(unit.code().position() == 0 && unit.code().hasRemaining(), "Code buffer bounds");
            require(unit.configuration().position() == 0, "Configuration position");
            require(Arrays.equals(bytes(unit.configuration()), CONFIG), "Configuration changed by format");
            String resource = switch (type) {
              case DOTNET_DLL -> "/command-vnc.dotnet_dll";
              case DOTNET_EXE -> "/command-vnc.dotnet_exe";
              case SHELLCODE_NATIVE -> arch == Architecture.X86
                  ? "/command-vnc.native32_shellcode" : "/command-vnc.native64_shellcode";
              case NATIVE_LIB -> os == OperatingSystem.WINDOWS
                  ? (arch == Architecture.X86 ? "/command-vnc.native32_dll" : "/command-vnc.native64_dll")
                  : "/command-vnc-linux.native64_so";
            };
            byte[] original = resource(resource);
            byte[] code = bytes(unit.code());
            if (type == ExecUnitType.SHELLCODE_NATIVE) {
              require(unit.entrypoint() == null, "Shellcode entrypoint");
              require(!Arrays.equals(code, original), "Shellcode was not patched");
              require(count(original, "QQQWWWEEE".getBytes(StandardCharsets.US_ASCII)) == 1,
                  "Native shellcode must contain one ASCII pipe placeholder");
              require(count(code, pipe.getBytes(StandardCharsets.US_ASCII)) == 1,
                  "Patched ASCII pipe missing");
              require(!contains(code, "QQQWWWEEE".getBytes(StandardCharsets.US_ASCII)),
                  "Unpatched ASCII pipe remains");
              require(Arrays.equals(code, legacyShellcode(os, arch, pipe)),
                  "generateShellCode selected different native architecture bytes");
            } else {
              require(Arrays.equals(code, original), "Loader resource was modified: " + resource);
              if (type == ExecUnitType.DOTNET_DLL || type == ExecUnitType.DOTNET_EXE) {
                verifyManagedPe(code, type == ExecUnitType.DOTNET_DLL);
                String entrypoint = type == ExecUnitType.DOTNET_DLL
                    ? new String(resource(resource + "_method"), StandardCharsets.UTF_8).trim() : null;
                require(java.util.Objects.equals(entrypoint, unit.entrypoint()), "DLL entrypoint metadata");
              } else if (os == OperatingSystem.WINDOWS) {
                verifyNativePe(code, arch);
                require("start".equals(unit.entrypoint()), "Windows native entrypoint");
              } else {
                require(code.length > 20 && code[0] == 0x7f && code[1] == 'E'
                    && code[2] == 'L' && code[3] == 'F' && code[4] == 2, "Expected ELF64 library");
                require("run".equals(unit.entrypoint()), "Linux entrypoint");
              }
            }
            // Loading/generation must return independent code/configuration buffers.
            unit.code().put(0, (byte) 0);
            unit.configuration().position(unit.configuration().limit());
            ExecUnit again = generate(name, os, arch, type, pipe);
            require(Arrays.equals(code, bytes(again.code())), "Mutated shared artifact");
            require(again.configuration().position() == 0
                && Arrays.equals(CONFIG, bytes(again.configuration())), "Reused configuration cursor");
          }
        }
      }
    }
    System.out.println("Execution format selection, PE roles, entrypoints and resource bytes verified.");
  }

  private static Set<ExecUnitType> supported(OperatingSystem os, Architecture arch) {
    return VncCommand.supportedTypes(metadata(os, arch));
  }

  private static ExecUnit generate(String name, OperatingSystem os, Architecture arch,
      ExecUnitType type, String pipe) throws Exception {
    return new VncCommand(agent(os, arch), PARSED).generateExecUnit(type, pipe);
  }

  private static AgentMetadata metadata(OperatingSystem os, Architecture arch) {
    return AgentMetadata.builder(new java.util.UUID(0L, 1L))
        .os(os)
        .processArch(arch)
        .build();
  }

  private static AgentInfo agent(OperatingSystem os, Architecture arch) {
    return (AgentInfo) Proxy.newProxyInstance(AgentInfo.class.getClassLoader(),
        new Class<?>[] {AgentInfo.class}, (proxy, method, args) -> switch (method.getName()) {
          case "getLatestMetadata" -> metadata(os, arch);
          case "getType" -> AgentType.SHELLCODE_AGENT;
          default -> throw new AssertionError("Unexpected agent call: " + method);
        });
  }

  private static byte[] resource(String path) throws Exception {
    try (var input = ExecUnitFormatsCheck.class.getResourceAsStream(path)) {
      require(input != null, "Missing resource: " + path);
      return input.readAllBytes();
    }
  }

  private static byte[] legacyShellcode(OperatingSystem os, Architecture arch, String pipe)
      throws Exception {
    Object value = new VncCommand(agent(os, arch), PARSED).generateShellCode(
        pipe, metadata(os, arch));
    java.util.List<java.lang.reflect.Method> candidates = Arrays.stream(
            value.getClass().getMethods())
        .filter(method -> method.getParameterCount() == 0
            && method.getReturnType() == ByteBuffer.class
            && !method.getName().equals("configurationBuffer"))
        .toList();
    require(candidates.size() == 1, "Unexpected ShellCodeWithConf byte-buffer accessors");
    return bytes((ByteBuffer) candidates.getFirst().invoke(value));
  }

  private static byte[] bytes(ByteBuffer input) {
    byte[] result = new byte[input.remaining()];
    input.asReadOnlyBuffer().get(result);
    return result;
  }

  private static void verifyManagedPe(byte[] bytes, boolean dll) {
    require(bytes.length > 64 && bytes[0] == 'M' && bytes[1] == 'Z', "Expected PE image");
    ByteBuffer pe = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    int header = pe.getInt(0x3c);
    require(pe.getInt(header) == 0x4550, "PE signature");
    require(((pe.getShort(header + 22) & 0x2000) != 0) == dll, "PE DLL/EXE role");
    int optional = header + 24;
    int directory = optional + (pe.getShort(optional) == 0x20b ? 112 : 96);
    require(pe.getInt(directory + 14 * 8) != 0, "Missing CLR header");
  }

  private static void verifyNativePe(byte[] bytes, Architecture arch) {
    require(bytes.length > 64 && bytes[0] == 'M' && bytes[1] == 'Z', "Expected native PE image");
    ByteBuffer pe = ByteBuffer.wrap(bytes).order(ByteOrder.LITTLE_ENDIAN);
    int header = pe.getInt(0x3c);
    require(pe.getInt(header) == 0x4550, "Native PE signature");
    int machine = Short.toUnsignedInt(pe.getShort(header + 4));
    require(machine == (arch == Architecture.X86 ? 0x14c : 0x8664), "Native process architecture");
    require((pe.getShort(header + 22) & 0x2000) != 0, "Native PE must be a DLL");
    int optional = header + 24;
    int directories = optional + (arch == Architecture.X86 ? 96 : 112);
    require(pe.getInt(directories + 14 * 8) == 0, "Native DLL must not contain a CLR header");
  }

  private static boolean contains(byte[] bytes, byte[] value) {
    return count(bytes, value) != 0;
  }

  private static int count(byte[] bytes, byte[] value) {
    int count = 0;
    for (int offset = 0; offset <= bytes.length - value.length; offset++) {
      if (Arrays.equals(bytes, offset, offset + value.length, value, 0, value.length)) {
        count++;
      }
    }
    return count;
  }

  private static void require(boolean condition, String message) {
    if (!condition) throw new AssertionError(message);
  }
}
