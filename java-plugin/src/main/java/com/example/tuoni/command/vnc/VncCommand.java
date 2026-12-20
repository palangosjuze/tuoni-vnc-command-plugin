package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.command.CommandContext;
import com.shelldot.tuoni.plugin.sdk.command.CommandStatus;
import com.shelldot.tuoni.plugin.sdk.command.ExecUnit;
import com.shelldot.tuoni.plugin.sdk.command.ExecUnitCommand;
import com.shelldot.tuoni.plugin.sdk.command.ExecUnitType;
import com.shelldot.tuoni.plugin.sdk.command.ShellcodeCommand;
import com.shelldot.tuoni.plugin.sdk.command.result.CommandResultCollection;
import com.shelldot.tuoni.plugin.sdk.command.result.CommandResultEditor;
import com.shelldot.tuoni.plugin.sdk.common.AgentInfo;
import com.shelldot.tuoni.plugin.sdk.common.AgentType;
import com.shelldot.tuoni.plugin.sdk.common.AgentMetadata;
import com.shelldot.tuoni.plugin.sdk.common.Architecture;
import com.shelldot.tuoni.plugin.sdk.common.OperatingSystem;
import com.shelldot.tuoni.plugin.sdk.common.PluginIpcType;
import com.shelldot.tuoni.plugin.sdk.common.ShellCodeWithConf;
import com.shelldot.tuoni.plugin.sdk.common.configuration.Configuration;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.CommandUpdateUnsupportedException;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.ExecutionException;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.InitializationException;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.SerializationException;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.ValidationException;
import com.shelldot.tuoni.plugin.sdk.job.JobMessage;
import com.shelldot.tuoni.plugin.sdk.job.JobStatus;
import com.shelldot.tuoni.plugin.sdk.job.source.CommandJobSource;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.CodingErrorAction;
import java.nio.charset.StandardCharsets;
import java.util.Set;

public class VncCommand implements ExecUnitCommand, ShellcodeCommand {

  private static final String SHELLCODE_X86_RESOURCE = "/command-vnc.native32_shellcode";
  private static final String SHELLCODE_X64_RESOURCE = "/command-vnc.native64_shellcode";
  private static final String LINUX_RESOURCE = "/command-vnc-linux.native64_so";
  private final AgentInfo agentInfo;
  private final VncCommandConfiguration configuration;
  private final VncBridgeJob bridge;
  private final VncRelayCodec relay = new VncRelayCodec();
  private boolean endpointPublished;

  public VncCommand(
      int commandId,
      AgentInfo agentInfo,
      VncCommandConfiguration configuration,
      CommandContext commandContext) throws InitializationException {
    this.agentInfo = agentInfo;
    this.configuration = configuration;
    if (agentInfo == null || agentInfo.getType() != AgentType.SHELLCODE_AGENT
        || supportedTypes(agentInfo.getLatestMetadata()).isEmpty()) {
      throw new InitializationException("VNC is unsupported by this agent metadata/type");
    }
    // The viewer header names the beacon user this desktop belongs to.
    VncBridgeJob candidate = new VncBridgeJob(configuration, commandContext,
        agentInfo.getLatestMetadata().username());
    try {
      candidate.bind();
      commandContext.getPluginContext().getJobManager()
          .registerJob(candidate, new CommandJobSource(commandId));
      candidate.start();
      this.bridge = candidate;
    } catch (IOException | RuntimeException error) {
      candidate.closeAndJoin();
      throw new InitializationException("Unable to start the Tuoni-side VNC bridge", error);
    }
  }

  /** Resource-selection constructor for the Docker format check; starts no job. */
  VncCommand(AgentInfo agentInfo, VncCommandConfiguration configuration) {
    this.agentInfo = agentInfo;
    this.configuration = configuration;
    this.bridge = null;
  }

  @Override
  public Set<ExecUnitType> getSupportedExecUnitTypes() {
    // Report only execution formats available for this invocation's latest agent
    // metadata. Keep this selection consistent with the template's compatibility
    // check and the resource/entrypoint guards in both generation methods.
    return supportedTypes(agentInfo.getLatestMetadata());
  }

  @Override
  public ExecUnit generateExecUnit(ExecUnitType type, String pipeName)
      throws SerializationException, ValidationException {
    AgentMetadata metadata = agentInfo.getLatestMetadata();
    if (!supportedTypes(metadata).contains(type)) {
      throw new SerializationException(
          "Unsupported execution unit type " + type + " for agent " + metadata);
    }
    String resource = switch (type) {
      case SHELLCODE_NATIVE -> shellcodeResource(metadata);
      case DOTNET_DLL -> "/command-vnc.dotnet_dll";
      case DOTNET_EXE -> "/command-vnc.dotnet_exe";
      case NATIVE_LIB -> metadata.os() == OperatingSystem.WINDOWS
          ? (metadata.processArch() == Architecture.X86
              ? "/command-vnc.native32_dll" : "/command-vnc.native64_dll")
          : LINUX_RESOURCE;
    };
    // The code resource is the executable artifact; configuration is a separate
    // inner payload decoded by the Windows Initialize/Linux run implementation.
    // Extend the shared configuration encoder when fields are added; use the same
    // bytes as generateShellCode and return a
    // fresh buffer at position zero with an exact limit. The SDK adds host framing.
    // Keep Linux's run export and Windows's start export/managed arguments/shellcode patch aligned with the
    // packaged artifact; reject unavailable OS/process-architecture/type combinations.
    return ExecUnit.builder()
        .code(type == ExecUnitType.SHELLCODE_NATIVE
            ? ShellcodeResource.loadNativeShellcode(getClass(), resource, pipeName)
            : ShellcodeResource.read(getClass(), resource))
        .type(type)
        .ipcType(PluginIpcType.NAMED_PIPE)
        .configuration(serializeConfiguration())
        .entrypoint(switch (type) {
          case DOTNET_DLL -> ShellcodeResource.dllEntrypoint(getClass(), resource);
          case NATIVE_LIB -> metadata.os() == OperatingSystem.WINDOWS ? "start" : "run";
          default -> null;
        })
        .build();
  }

  @Override
  public ShellCodeWithConf generateShellCode(String pipeName, AgentMetadata latestAgentMetadata)
      throws SerializationException, ValidationException {
    Set<ExecUnitType> supported = supportedTypes(latestAgentMetadata);
    if (!supported.contains(ExecUnitType.SHELLCODE_NATIVE)) {
      // Linux has no position-independent shellcode. Tuoni calls this legacy
      // form for an agent that reports no exec-unit capabilities, because it
      // cannot choose NATIVE_LIB for it. Such an agent recognizes an ELF shared
      // object in the payload, loads it with dlopen(), and calls its exported
      // main() with the agent-created FIFO paths as argv[1] (read) and argv[2]
      // (write); nothing is patched into the image.
      if (!supported.contains(ExecUnitType.NATIVE_LIB)) {
        throw new SerializationException("Unsupported shellcode agent: " + latestAgentMetadata);
      }
      return new ShellCodeWithConf(ShellcodeResource.read(getClass(), LINUX_RESOURCE),
          serializeConfiguration(), PluginIpcType.NAMED_PIPE);
    }
    // This is the shellcode delivery path for the same invocation, not a second
    // configuration format. Keep the shared encoder used by generateExecUnit,
    // preserving independent readable buffer positions. pipeName
    // is patched into the matching native-architecture Windows resource as an exact
    // nine-byte ASCII argument. Report resource/encoding failures as SerializationException.
    return new ShellCodeWithConf(
        ShellcodeResource.loadNativeShellcode(
            getClass(), shellcodeResource(latestAgentMetadata), pipeName),
        serializeConfiguration(),
        PluginIpcType.NAMED_PIPE);
  }

  private ByteBuffer serializeConfiguration() {
    return configuration.toPayload();
  }

  static Set<ExecUnitType> supportedTypes(AgentMetadata metadata) {
    // Match the agent process architecture to artifacts actually built and packaged;
    // the OS architecture alone cannot prove that an artifact can run in the process.
    // Linux has only an x64 library. Windows has separately converted x86/x64
    // native shellcode plus AnyCPU managed alternatives.
    // ARM and unknown architectures have no artifact.
    if (metadata == null || metadata.os() == null) {
      return Set.of();
    }
    return switch (metadata.os()) {
      case WINDOWS -> metadata.processArch() == Architecture.X86
              || metadata.processArch() == Architecture.X64
          ? Set.of(ExecUnitType.SHELLCODE_NATIVE, ExecUnitType.DOTNET_DLL,
            ExecUnitType.DOTNET_EXE, ExecUnitType.NATIVE_LIB)
          : Set.of();
      case LINUX -> metadata.processArch() == Architecture.X64
          ? Set.of(ExecUnitType.NATIVE_LIB) : Set.of();
      default -> Set.of();
    };
  }

  private static String shellcodeResource(AgentMetadata metadata) throws SerializationException {
    return switch (metadata.processArch()) {
      case X86 -> SHELLCODE_X86_RESOURCE;
      case X64 -> SHELLCODE_X64_RESOURCE;
      default -> throw new SerializationException(
          "No native shellcode for process architecture " + metadata.processArch());
    };
  }

  @Override
  public void parseResult(
      ByteBuffer buffer,
      boolean isFinalResult,
      CommandResultCollection previousResult,
      CommandResultEditor editor)
      throws SerializationException {
    try {
      relay.accept(buffer, isFinalResult, (type, payload) -> {
        switch (type) {
          case VncRelayCodec.TYPE_DATA -> {
            if (bridge != null) {
              bridge.forwardTargetData(payload);
            }
          }
          case VncRelayCodec.TYPE_NOTICE -> {
            String notice = decodeNotice(payload);
            String prefix = !endpointPublished && bridge != null
                ? "VNC listener: " + bridge.endpoint() + "\nWeb UI: "
                    + bridge.webEndpoint() + "\n" : "";
            editor.appendTextResult("output", prefix + notice + "\n");
            endpointPublished = true;
          }
          default -> throw new SerializationException(
              "Exec-unit sent an invalid Java-bound VNC relay type: " + type);
        }
      });
      // Tuoni 0.17.4 collects the result snapshot itself after parseResult, but
      // only if the plugin committed one. A DATA-only or final frame without a
      // commit makes the server throw "cannot get uncommitted modifications",
      // discard the frame and skip its status change, so an empty commit is
      // still required. Nothing was modified for DATA-only frames.
      editor.commit();
      if (isFinalResult && bridge != null) {
        bridge.targetTerminatedAndJoin();
      }
    } catch (SerializationException error) {
      relay.discard();
      if (bridge != null) {
        bridge.targetTerminatedAndJoin(JobStatus.FAILED,
            JobMessage.ofError("Malformed VNC result stream", error));
      }
      throw error;
    }
  }

  @Override
  public ByteBuffer serializeCommandUpdate(Configuration updateConfiguration)
      throws SerializationException, ValidationException, CommandUpdateUnsupportedException {
    // Optional: Replace this if the command accepts updates while running.
    // Validate updateConfiguration with explicit patch/replacement semantics and
    // encode only the agreed inner update payload. The native update callback must
    // decode that representation and apply a valid candidate atomically. Return a
    // fresh buffer at position zero; use ValidationException for invalid fields and
    // SerializationException for encoding errors. Keep this exception when updates
    // are unsupported rather than accepting an update that native code ignores.
    throw CommandUpdateUnsupportedException.forTemplateName(VncCommandTemplate.NAME);
  }

  @Override
  public void markStatus(CommandStatus status) {
    switch (status) {
      case COMPLETE -> {
        relay.discard();
        if (bridge != null) {
          bridge.targetTerminatedAndJoin(JobStatus.FINISHED,
              JobMessage.ofInfo("VNC exec-unit completed"));
        }
      }
      case CANCELED -> {
        // Stopping the ongoing command is an operator action. The exec-unit shuts
        // down cleanly and reports success, so the job ends finished, not failed.
        relay.discard();
        if (bridge != null) {
          bridge.targetTerminatedAndJoin(JobStatus.FINISHED,
              JobMessage.ofInfo("VNC command stopped by the operator"));
        }
      }
      case FAILED -> {
        relay.discard();
        if (bridge != null) {
          bridge.targetTerminatedAndJoin(JobStatus.FAILED,
              JobMessage.ofError("VNC exec-unit failed"));
        }
      }
    }
  }

  @Override
  public void forceStop() throws ExecutionException {
    // Reached when the server stops the command (operator stop or shutdown).
    // The session ended on request, so it is not reported as a failure.
    relay.discard();
    if (bridge != null) {
      bridge.targetTerminatedAndJoin(JobStatus.FINISHED,
          JobMessage.ofInfo("VNC command stopped"));
    }
  }

  @Override
  public void notifyAgentChanged(AgentInfo changedAgent) {
    if (changedAgent == null || !changedAgent.isActive()) {
      relay.discard();
      if (bridge != null) {
        bridge.targetTerminatedAndJoin(JobStatus.FAILED,
            JobMessage.ofError("VNC agent became inactive"));
      }
    }
  }

  private static String decodeNotice(ByteBuffer payload) throws SerializationException {
    try {
      return StandardCharsets.UTF_8.newDecoder()
          .onMalformedInput(CodingErrorAction.REPORT)
          .onUnmappableCharacter(CodingErrorAction.REPORT)
          .decode(payload.asReadOnlyBuffer()).toString();
    } catch (CharacterCodingException error) {
      throw new SerializationException("VNC notice must be valid UTF-8", error);
    }
  }
}
