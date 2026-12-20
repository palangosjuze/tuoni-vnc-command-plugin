package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.command.Command;
import com.shelldot.tuoni.plugin.sdk.command.CommandContext;
import com.shelldot.tuoni.plugin.sdk.command.CommandTemplate;
import com.shelldot.tuoni.plugin.sdk.command.ExecUnitType;
import com.shelldot.tuoni.plugin.sdk.common.AgentInfo;
import com.shelldot.tuoni.plugin.sdk.common.AgentType;
import com.shelldot.tuoni.plugin.sdk.common.configuration.Configuration;
import com.shelldot.tuoni.plugin.sdk.common.configuration.ConfigurationSchema;
import com.shelldot.tuoni.plugin.sdk.common.configuration.JsonConfiguration;
import com.shelldot.tuoni.plugin.sdk.common.configuration.NamedConfiguration;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.InitializationException;
import com.shelldot.tuoni.plugin.sdk.common.exceptions.ValidationException;
import java.util.List;
import java.util.Set;

public class VncCommandTemplate implements CommandTemplate {

  static final String NAME = "vnc";

  @Override
  public Set<ExecUnitType> getSupportedExecUnitTypes() {
    // Advertise the union of execution formats supplied by this command template.
    // Per-agent checks below and on VncCommand must narrow it to resources
    // that match the agent's OS and process architecture before code is generated.
    return Set.of(ExecUnitType.SHELLCODE_NATIVE, ExecUnitType.DOTNET_DLL,
        ExecUnitType.DOTNET_EXE, ExecUnitType.NATIVE_LIB);
  }

  @Override
  public String getName() {
    // This name identifies the command for registration, configuration examples and
    // unsupported-update errors. Choose a stable name when creating a real command.
    return NAME;
  }

  @Override
  public String getDescription() {
    return "Tunnels an interactive current-user VNC desktop through the beacon without a target port.";
  }

  @Override
  public List<NamedConfiguration> getExampleConfigurations() {
    JsonConfiguration network = () -> """
        {
          "port": 5901,
          "bindAddress": "0.0.0.0",
          "maxFps": 8,
          "viewOnly": false,
          "clipboard": true
        }
        """;
    return List.of(new NamedConfiguration("network-5901", network));
  }

  @Override
  public ConfigurationSchema getConfigurationSchema() {
    // Supply the operator-facing JSON and upload field definitions. Keep this schema
    // consistent with Java validation and the values encoded for both native targets.
    return new VncCommandConfigurationSchema();
  }

  @Override
  public boolean canSendToAgent(AgentInfo agentInfo) {
    // Decide whether this command can be offered to this agent before an invocation
    // is created. Check agent type, metadata, OS and process architecture against the
    // built artifacts; a supported OS alone does not establish architecture support.
    // Keep direct generation calls equally guarded, including unknown metadata.
    return agentInfo != null && agentInfo.getType() == AgentType.SHELLCODE_AGENT
        && !VncCommand.supportedTypes(agentInfo.getLatestMetadata()).isEmpty();
  }

  @Override
  public void validateConfiguration(Configuration configuration, AgentInfo agentInfo)
      throws ValidationException {
    VncCommandConfiguration.fromConfiguration(configuration);
  }

  @Override
  public Command createCommand(
      int commandId,
      AgentInfo agentInfo,
      Configuration configuration,
      CommandContext commandContext)
      throws ValidationException, InitializationException {
    VncCommandConfiguration parsed = VncCommandConfiguration.fromConfiguration(configuration);
    return new VncCommand(commandId, agentInfo, parsed, commandContext);
  }
}
