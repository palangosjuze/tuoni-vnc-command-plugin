package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.common.configuration.ConfigurationSchema;
import java.util.List;

/** Operator-facing schema for a beacon-tunneled VNC session. */
public record VncCommandConfigurationSchema() implements ConfigurationSchema {

  @Override
  public String jsonSchema() {
    return """
        {
          "$schema": "https://json-schema.org/draft/2020-12/schema",
          "type": "object",
          "properties": {
            "port": {
              "description": "Tuoni-server-side TCP port for one VNC viewer at a time",
              "type": "integer",
              "minimum": 1,
              "maximum": 65535
            },
            "bindAddress": {
              "description": "Tuoni-server-side listener address; defaults to all server interfaces",
              "type": "string",
              "minLength": 1,
              "maxLength": 255,
              "default": "0.0.0.0"
            },
            "maxFps": {
              "description": "Maximum target capture rate",
              "type": "integer",
              "minimum": 1,
              "maximum": 30,
              "default": 8
            },
            "viewOnly": {
              "description": "Disable pointer, keyboard and clipboard input",
              "type": "boolean",
              "default": false
            },
            "clipboard": {
              "description": "Allow VNC ClientCutText to update the target clipboard",
              "type": "boolean",
              "default": true
            }
          },
          "required": ["port"],
          "additionalProperties": false
        }
        """;
  }

  @Override
  public List<FileSchema> fileSchemas() {
    return List.of();
  }
}

