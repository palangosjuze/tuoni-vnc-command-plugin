package com.example.tuoni.command.vnc;

import java.io.InputStream;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.net.ServerSocket;
import java.net.URL;
import java.net.URLClassLoader;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Iterator;
import java.util.List;
import java.util.ServiceLoader;
import java.util.UUID;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

/** Runs with only this class and JDK code on its process classpath. */
public final class VncIsolatedJarCheck {
  private static final String COMMAND_PLUGIN =
      "com.shelldot.tuoni.plugin.sdk.command.CommandPlugin";
  private static final String JACKSON_EXCEPTION = "tools/jackson/core/JacksonException.class";

  public static void main(String[] args) throws Exception {
    Path pluginJar = Path.of(requiredProperty("vnc.plugin.jar")).toAbsolutePath();
    List<URL> hostUrls = classpathUrls(requiredProperty("vnc.host.classpath"));
    require(Files.isRegularFile(pluginJar), "Missing exported plugin JAR: " + pluginJar);

    try (URLClassLoader host = new URLClassLoader(
        hostUrls.toArray(URL[]::new), ClassLoader.getPlatformClassLoader());
        FilteredPluginLoader plugin = new FilteredPluginLoader(pluginJar.toUri().toURL(), host)) {
      exerciseIntact(pluginJar, host, plugin);
    }

    Path brokenJar = Files.createTempFile("command-plugin-vnc-missing-jackson-", ".jar");
    try {
      removeEntry(pluginJar, brokenJar, JACKSON_EXCEPTION);
      try (URLClassLoader host = new URLClassLoader(
          hostUrls.toArray(URL[]::new), ClassLoader.getPlatformClassLoader());
          FilteredPluginLoader plugin = new FilteredPluginLoader(brokenJar.toUri().toURL(), host)) {
        exerciseMissingDependency(host, plugin);
      }
    } finally {
      Files.deleteIfExists(brokenJar);
    }
    System.out.println("Exported JAR provider/factory isolation and missing-dependency regression verified.");
  }

  private static void exerciseIntact(Path pluginJar, ClassLoader host, ClassLoader plugin)
      throws Exception {
    require(plugin.getResource("command-vnc.native32_shellcode_input_dll") == null
            && plugin.getResource("command-vnc.native64_shellcode_input_dll") == null,
        "Exported plugin contains an internal Donut input DLL");
    Class<?> serviceClass = host.loadClass(COMMAND_PLUGIN);
    List<Object> providers = providers(serviceClass, plugin);
    require(providers.size() == 1, "Expected one command provider");
    Object provider = providers.getFirst();
    require(provider.getClass().getClassLoader() == plugin,
        "Provider was not loaded from the isolated plugin");
    Path providerSource = Path.of(provider.getClass().getProtectionDomain()
        .getCodeSource().getLocation().toURI());
    require(Files.isSameFile(pluginJar, providerSource), "Provider source is not the exported JAR");

    AtomicReference<Object> registeredJob = new AtomicReference<>();
    List<byte[]> fastTrack = new ArrayList<>();
    HostContexts contexts = hostContexts(host, registeredJob, fastTrack);
    invoke(provider, "init", contexts.pluginContextClass(), contexts.pluginContext());

    List<?> templates = asList(invoke(provider, "getCommandTemplates"));
    require(templates.size() == 1, "Expected one command template");
    Object template = templates.getFirst();
    require("vnc".equals(invoke(template, "getName")), "Unexpected template name");
    require(invoke(template, "getDescription") != null, "Missing description");
    require((Boolean) invoke(template, "isUserCreatable"), "VNC template is not user-creatable");
    require(!asSet(invoke(template, "getSupportedExecUnitTypes")).isEmpty(),
        "Missing supported execution types");

    Object schema = invoke(template, "getConfigurationSchema");
    String schemaText = (String) invoke(schema, "jsonSchema");
    require(schemaText.contains("\"port\"") && asList(invoke(schema, "fileSchemas")).isEmpty(),
        "Schema was not exercised");
    invoke(template, "getUpdateSchema");
    List<?> examples = asList(invoke(template, "getExampleConfigurations"));
    require(examples.size() == 1, "Expected one configuration example");
    Object exampleConfiguration = invoke(examples.getFirst(), "configuration");
    require(((String) call(host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.common.configuration.JsonConfiguration"),
        exampleConfiguration, "toJSON")).contains("5901"),
        "Example JSON was not serialized");

    Object metadata = metadata(host, "WINDOWS", "X64");
    Object agent = agent(host, metadata, true);
    int port = freePort();
    Object valid = jsonConfiguration(host, "{\"port\":" + port + "}");
    Object invalid = jsonConfiguration(host, "{\"port\":0}");
    Class<?> configurationClass = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.common.configuration.Configuration");
    Class<?> agentInfoClass = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.AgentInfo");
    Class<?> commandContextClass = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.command.CommandContext");
    invoke(template, "validateConfiguration", new Class<?>[] {configurationClass, agentInfoClass},
        exampleConfiguration, agent);
    invoke(template, "validateConfiguration", new Class<?>[] {configurationClass, agentInfoClass},
        valid, agent);
    expectCause("com.shelldot.tuoni.plugin.sdk.common.exceptions.ValidationException", () ->
        invoke(template, "validateConfiguration", new Class<?>[] {
            configurationClass, agentInfoClass}, invalid, agent));
    expectCause("com.shelldot.tuoni.plugin.sdk.common.exceptions.ValidationException", () ->
        invoke(template, "createCommand", new Class<?>[] {
            int.class, agentInfoClass, configurationClass, commandContextClass},
            72, agent, invalid, contexts.commandContext()));

    Object command = invoke(template, "createCommand", new Class<?>[] {
        int.class, agentInfoClass, configurationClass, commandContextClass},
        73, agent, valid, contexts.commandContext());
    Object job = registeredJob.get();
    try {
    require(job != null, "Factory did not register the command Job");
    List<?> resources = asList(call(host.loadClass("com.shelldot.tuoni.plugin.sdk.job.Job"),
        job, "getOpenResources"));
    require(resources.size() == 1 && ((Integer) invoke(resources.getFirst(), "port")) == port,
        "VNC job port was not exposed");

    Class<?> execUnitType = host.loadClass("com.shelldot.tuoni.plugin.sdk.command.ExecUnitType");
    Object nativeLib = enumValue(execUnitType, "NATIVE_LIB");
    Object unit = invoke(command, "generateExecUnit", new Class<?>[] {
        execUnitType, String.class}, nativeLib, "ignored-native-pipe");
    require("start".equals(invoke(unit, "entrypoint")), "Windows native entrypoint");
    ByteBuffer startup = (ByteBuffer) invoke(unit, "configuration");
    require(startup.position() == 0 && startup.limit() == 15,
        "Native startup payload bounds");
    byte[] startupBytes = bytes(startup);
    require(startupBytes[0] == 1 && startupBytes[1] == 3 && startupBytes[2] == 8
        && startupBytes[6] == 7, "Native startup payload values");

    Object shellcode = invoke(command, "generateShellCode", new Class<?>[] {
        String.class, host.loadClass("com.shelldot.tuoni.plugin.sdk.common.AgentMetadata")},
        "TESTPIPE1", metadata);
    ByteBuffer shellcodeConfiguration = (ByteBuffer) invoke(shellcode, "configurationBuffer");
    require(Arrays.equals(startupBytes, bytes(shellcodeConfiguration)),
        "Shellcode and exec-unit configuration differ");

    StringBuilder visibleOutput = new StringBuilder();
    // One commit per parseResult invocation: Tuoni 0.17.4 takes a committed
    // snapshot after every frame, including fragments without a complete record.
    AtomicInteger commits = new AtomicInteger();
    Object editor = resultEditor(host, visibleOutput, commits);
    Class<?> resultCollection = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.command.result.CommandResultCollection");
    Class<?> resultEditor = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.command.result.CommandResultEditor");
    byte[] notice = relayNotice("desktop ready");
    invoke(command, "parseResult", new Class<?>[] {
        ByteBuffer.class, boolean.class, resultCollection, resultEditor},
        ByteBuffer.wrap(notice, 0, 3).slice().asReadOnlyBuffer(), false, null, editor);
    invoke(command, "parseResult", new Class<?>[] {
        ByteBuffer.class, boolean.class, resultCollection, resultEditor},
        ByteBuffer.wrap(notice, 3, notice.length - 3).slice(), false, null, editor);
    require(visibleOutput.toString().contains("VNC listener: 0.0.0.0:" + port)
        && visibleOutput.toString().contains("Web UI: http://<Tuoni-server-IP>:" + port)
        && visibleOutput.toString().contains("desktop ready") && commits.get() == 2,
        "NOTICE was not parsed and committed");

    Class<?> commandStatus = host.loadClass("com.shelldot.tuoni.plugin.sdk.command.CommandStatus");
    invoke(command, "markStatus", commandStatus, enumValue(commandStatus, "COMPLETE"));
    call(host.loadClass("com.shelldot.tuoni.plugin.sdk.job.Job"), job, "forceStop");
    boolean joined = (Boolean) call(host.loadClass("com.shelldot.tuoni.plugin.sdk.job.Job"),
        job, "join", new Class<?>[] {long.class, TimeUnit.class}, 2L, TimeUnit.SECONDS);
    require(joined && fastTrack.isEmpty(),
        "Terminal cleanup left Java work or emitted SHUTDOWN");
    } finally {
      if (job != null) {
        try {
          call(host.loadClass("com.shelldot.tuoni.plugin.sdk.job.Job"), job, "forceStop");
          call(host.loadClass("com.shelldot.tuoni.plugin.sdk.job.Job"),
              job, "join", new Class<?>[] {long.class, TimeUnit.class},
              2L, TimeUnit.SECONDS);
        } catch (Throwable ignored) {
          // Preserve the verification failure while making a bounded cleanup attempt.
        }
      }
    }
  }

  private static void exerciseMissingDependency(ClassLoader host, ClassLoader plugin)
      throws Exception {
    Class<?> serviceClass = host.loadClass(COMMAND_PLUGIN);
    Object template = asList(invoke(providers(serviceClass, plugin).getFirst(),
        "getCommandTemplates")).getFirst();
    Object metadata = metadata(host, "WINDOWS", "X64");
    Object agent = agent(host, metadata, true);
    Object valid = jsonConfiguration(host, "{\"port\":" + freePort() + "}");
    Class<?> configuration = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.common.configuration.Configuration");
    Class<?> agentInfo = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.AgentInfo");
    try {
      invoke(template, "validateConfiguration", new Class<?>[] {configuration, agentInfo},
          valid, agent);
      throw new AssertionError("Broken JAR resolved a deleted plugin-private dependency");
    } catch (Throwable error) {
      require(causeText(error).replace('.', '/').contains("tools/jackson/core/JacksonException"),
          "Broken JAR failed for an unrelated reason: " + causeText(error));
    }
  }

  private static HostContexts hostContexts(ClassLoader host, AtomicReference<Object> job,
      List<byte[]> fastTrack) throws Exception {
    Class<?> jobContextClass = host.loadClass("com.shelldot.tuoni.plugin.sdk.job.JobContext");
    Object jobContext = proxy(jobContextClass, (target, method, args) -> switch (method.getName()) {
      case "getCurrentStatus" -> enumValue(
          host.loadClass("com.shelldot.tuoni.plugin.sdk.job.JobStatus"), "INITIALIZING");
      case "updateJobStatus", "addJobMessage" -> null;
      default -> objectMethod(target, method, args);
    });

    Class<?> jobClass = host.loadClass("com.shelldot.tuoni.plugin.sdk.job.Job");
    Class<?> jobManagerClass = host.loadClass("com.shelldot.tuoni.plugin.sdk.job.JobManager");
    Object jobManager = proxy(jobManagerClass, (target, method, args) -> switch (method.getName()) {
      case "registerJob" -> {
        require(job.compareAndSet(null, args[0]), "Registered more than one job");
        call(jobClass, args[0], "init", new Class<?>[] {long.class, jobContextClass},
            997L, jobContext);
        yield null;
      }
      case "getPluginJobs" -> job.get() == null ? List.of() : List.of(job.get());
      default -> objectMethod(target, method, args);
    });

    Class<?> pluginContextClass = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.command.CommandPluginContext");
    Object pluginContext = proxy(pluginContextClass,
        (target, method, args) -> method.getName().equals("getJobManager")
            ? jobManager : objectMethod(target, method, args));

    Class<?> commandContextClass = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.command.CommandContext");
    Object commandContext = proxy(commandContextClass, (target, method, args) ->
        switch (method.getName()) {
          case "getPluginContext" -> pluginContext;
          case "updateCommandWithFastTrack" -> {
            fastTrack.add(bytes((ByteBuffer) args[0]));
            yield null;
          }
          default -> objectMethod(target, method, args);
        });
    return new HostContexts(pluginContextClass, pluginContext, commandContext);
  }

  private static Object metadata(ClassLoader host, String os, String arch) throws Exception {
    Class<?> metadata = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.AgentMetadata");
    Object builder = metadata.getMethod("builder", UUID.class).invoke(null, new UUID(4L, 2L));
    Class<?> builderType = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.common.AgentMetadata$Builder");
    Class<?> operatingSystem = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.OperatingSystem");
    Class<?> architecture = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.Architecture");
    call(builderType, builder, "os", new Class<?>[] {operatingSystem},
        enumValue(operatingSystem, os));
    call(builderType, builder, "processArch", new Class<?>[] {architecture},
        enumValue(architecture, arch));
    return call(builderType, builder, "build");
  }

  private static Object agent(ClassLoader host, Object metadata, boolean active) throws Exception {
    Class<?> typeClass = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.AgentType");
    Class<?> infoClass = host.loadClass("com.shelldot.tuoni.plugin.sdk.common.AgentInfo");
    return proxy(infoClass, (target, method, args) -> switch (method.getName()) {
      case "getGuid" -> new UUID(9L, 1L);
      case "getLatestMetadata" -> metadata;
      case "getType" -> enumValue(typeClass, "SHELLCODE_AGENT");
      case "isActive" -> active;
      default -> objectMethod(target, method, args);
    });
  }

  private static Object jsonConfiguration(ClassLoader host, String text) throws Exception {
    Class<?> json = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.common.configuration.JsonConfiguration");
    return proxy(json, (target, method, args) -> method.getName().equals("toJSON")
        ? text : objectMethod(target, method, args));
  }

  private static Object resultEditor(ClassLoader host, StringBuilder output, AtomicInteger commits)
      throws Exception {
    Class<?> editor = host.loadClass(
        "com.shelldot.tuoni.plugin.sdk.command.result.CommandResultEditor");
    return proxy(editor, (target, method, args) -> switch (method.getName()) {
      case "appendTextResult" -> {
        require("output".equals(args[0]), "Unexpected result entry");
        output.append((String) args[1]);
        yield null;
      }
      case "commit" -> {
        commits.incrementAndGet();
        yield null;
      }
      default -> objectMethod(target, method, args);
    });
  }

  private static byte[] relayNotice(String text) {
    byte[] value = text.getBytes(java.nio.charset.StandardCharsets.UTF_8);
    return ByteBuffer.allocate(5 + value.length).order(ByteOrder.LITTLE_ENDIAN)
        .put((byte) 4).putInt(value.length).put(value).array();
  }

  private static int freePort() throws Exception {
    try (ServerSocket server = new ServerSocket(0)) {
      return server.getLocalPort();
    }
  }

  @SuppressWarnings({"rawtypes", "unchecked"})
  private static List<Object> providers(Class<?> service, ClassLoader plugin) {
    ServiceLoader<?> loader = ServiceLoader.load((Class) service, plugin);
    List<Object> providers = new ArrayList<>();
    Iterator<?> iterator = loader.iterator();
    while (iterator.hasNext()) {
      providers.add(iterator.next());
    }
    return providers;
  }

  private static void removeEntry(Path source, Path destination, String removed) throws Exception {
    boolean found = false;
    try (InputStream raw = Files.newInputStream(source);
        ZipInputStream input = new ZipInputStream(raw);
        ZipOutputStream output = new ZipOutputStream(Files.newOutputStream(destination))) {
      ZipEntry entry;
      while ((entry = input.getNextEntry()) != null) {
        if (entry.getName().equals(removed)) {
          found = true;
          continue;
        }
        output.putNextEntry(new ZipEntry(entry.getName()));
        input.transferTo(output);
        output.closeEntry();
      }
    }
    require(found, "Shaded JAR did not contain " + removed);
  }

  private static List<URL> classpathUrls(String value) throws Exception {
    List<URL> urls = new ArrayList<>();
    for (String path : value.split(java.io.File.pathSeparator)) {
      if (!path.isBlank()) {
        urls.add(Path.of(path).toUri().toURL());
      }
    }
    require(!urls.isEmpty(), "Host-contract classpath is empty");
    return urls;
  }

  private static Object proxy(Class<?> type, java.lang.reflect.InvocationHandler handler) {
    return Proxy.newProxyInstance(type.getClassLoader(), new Class<?>[] {type}, handler);
  }

  private static Object objectMethod(Object proxy, Method method, Object[] args) {
    return switch (method.getName()) {
      case "toString" -> proxy.getClass().getInterfaces()[0].getSimpleName() + " fixture";
      case "hashCode" -> System.identityHashCode(proxy);
      case "equals" -> proxy == args[0];
      default -> throw new AssertionError("Unexpected host-context call: " + method);
    };
  }

  private static Object invoke(Object target, String name, Object... args) throws Exception {
    Method selected = null;
    for (Method method : target.getClass().getMethods()) {
      if (method.getName().equals(name) && method.getParameterCount() == args.length) {
        selected = method;
        break;
      }
    }
    if (selected == null) {
      throw new NoSuchMethodException(target.getClass().getName() + "." + name);
    }
    return invokeMethod(selected, target, args);
  }

  private static Object invoke(Object target, String name, Class<?> parameter, Object argument)
      throws Exception {
    return invoke(target, name, new Class<?>[] {parameter}, argument);
  }

  private static Object invoke(Object target, String name, Class<?>[] parameters, Object... args)
      throws Exception {
    return invokeMethod(target.getClass().getMethod(name, parameters), target, args);
  }

  private static Object call(Class<?> declaringType, Object target, String name, Object... args)
      throws Exception {
    Method selected = null;
    for (Method method : declaringType.getMethods()) {
      if (method.getName().equals(name) && method.getParameterCount() == args.length) {
        selected = method;
        break;
      }
    }
    if (selected == null) {
      throw new NoSuchMethodException(declaringType.getName() + "." + name);
    }
    return invokeMethod(selected, target, args);
  }

  private static Object call(Class<?> declaringType, Object target, String name,
      Class<?>[] parameters, Object... args) throws Exception {
    return invokeMethod(declaringType.getMethod(name, parameters), target, args);
  }

  private static Object invokeMethod(Method method, Object target, Object... args) throws Exception {
    try {
      return method.invoke(target, args);
    } catch (InvocationTargetException error) {
      Throwable cause = error.getCause();
      if (cause instanceof Exception exception) {
        throw exception;
      }
      if (cause instanceof Error fatal) {
        throw fatal;
      }
      throw new RuntimeException(cause);
    }
  }

  private static void expectCause(String className, Checked operation) throws Exception {
    try {
      operation.run();
      throw new AssertionError("Expected " + className);
    } catch (Throwable error) {
      for (Throwable cursor = error; cursor != null; cursor = cursor.getCause()) {
        if (cursor.getClass().getName().equals(className)) {
          return;
        }
      }
      throw new AssertionError("Expected " + className + ", got " + causeText(error), error);
    }
  }

  private static String causeText(Throwable error) {
    StringBuilder result = new StringBuilder();
    for (Throwable cursor = error; cursor != null; cursor = cursor.getCause()) {
      if (!result.isEmpty()) {
        result.append(" -> ");
      }
      result.append(cursor.getClass().getName()).append(':').append(cursor.getMessage());
    }
    return result.toString();
  }

  @SuppressWarnings({"rawtypes", "unchecked"})
  private static Object enumValue(Class<?> type, String value) {
    return Enum.valueOf((Class<? extends Enum>) type, value);
  }

  private static byte[] bytes(ByteBuffer source) {
    ByteBuffer copy = source.asReadOnlyBuffer();
    byte[] bytes = new byte[copy.remaining()];
    copy.get(bytes);
    return bytes;
  }

  private static List<?> asList(Object value) {
    require(value instanceof List<?>, "Expected a List, got " + value);
    return (List<?>) value;
  }

  private static java.util.Set<?> asSet(Object value) {
    require(value instanceof java.util.Set<?>, "Expected a Set, got " + value);
    return (java.util.Set<?>) value;
  }

  private static String requiredProperty(String name) {
    String value = System.getProperty(name);
    require(value != null && !value.isBlank(), "Missing -D" + name);
    return value;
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

  private record HostContexts(
      Class<?> pluginContextClass, Object pluginContext, Object commandContext) {}

  /** Delegates only verified host contracts; plugin-private lookup is child-only. */
  private static final class FilteredPluginLoader extends URLClassLoader {
    private final ClassLoader host;

    FilteredPluginLoader(URL pluginJar, ClassLoader host) {
      super(new URL[] {pluginJar}, null);
      this.host = host;
    }

    @Override
    protected Class<?> loadClass(String name, boolean resolve) throws ClassNotFoundException {
      synchronized (getClassLoadingLock(name)) {
        Class<?> loaded = findLoadedClass(name);
        if (loaded == null) {
          if (delegated(name)) {
            loaded = host.loadClass(name);
          } else {
            try {
              loaded = findClass(name);
            } catch (ClassNotFoundException missingFromPlugin) {
              try {
                loaded = Class.forName(name, false, null);
              } catch (ClassNotFoundException missingFromBootstrap) {
                throw missingFromPlugin;
              }
            }
          }
        }
        if (resolve) {
          resolveClass(loaded);
        }
        return loaded;
      }
    }

    private static boolean delegated(String name) {
      return name.startsWith("java.") || name.startsWith("javax.") || name.startsWith("jdk.")
          || name.startsWith("sun.")
          || name.startsWith("com.shelldot.tuoni.plugin.sdk.")
          || name.startsWith("org.slf4j.") || name.startsWith("org.pf4j.");
    }
  }
}
