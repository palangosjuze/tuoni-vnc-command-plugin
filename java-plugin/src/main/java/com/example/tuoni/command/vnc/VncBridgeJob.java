package com.example.tuoni.command.vnc;

import com.shelldot.tuoni.plugin.sdk.command.CommandContext;
import com.shelldot.tuoni.plugin.sdk.command.manager.CommandOptions;
import com.shelldot.tuoni.plugin.sdk.job.Job;
import com.shelldot.tuoni.plugin.sdk.job.JobContext;
import com.shelldot.tuoni.plugin.sdk.job.JobMessage;
import com.shelldot.tuoni.plugin.sdk.job.JobResource;
import com.shelldot.tuoni.plugin.sdk.job.JobStatus;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

/** Persistent per-command endpoint that sequentially relays one VNC viewer at a time. */
final class VncBridgeJob implements Job {
  private static final int SOCKET_CHUNK_BYTES = 64 * 1024;
  private static final int OUTBOUND_RECORDS = 64;
  private static final OutboundChunk WRITER_STOP = new OutboundChunk(-1, new byte[0]);
  private static final CommandOptions FAST_TRACK_OPTIONS = CommandOptions.builder()
      .discardOnServerRestart(true)
      .allowSendRetries(false)
      .build();

  @FunctionalInterface
  interface FastTrackSender {
    void send(ByteBuffer bytes) throws Exception;
  }

  private record OutboundChunk(long viewerGeneration, byte[] bytes) {}
  private record ShutdownAttempt(boolean attempted, boolean delivered, Exception error) {}

  private final VncCommandConfiguration configuration;
  private final FastTrackSender sender;
  private final ArrayBlockingQueue<OutboundChunk> outbound =
      new ArrayBlockingQueue<>(OUTBOUND_RECORDS);
  private final Set<Thread> workers = new HashSet<>();
  private final Object workersLock = new Object();
  private final Object lifecycleLock = new Object();
  private final Object sendLock = new Object();
  private final Object viewerOutputLock = new Object();
  private final AtomicBoolean closed = new AtomicBoolean();
  private final AtomicReference<Exception> bridgeFailure = new AtomicReference<>();
  private final String webToken = UUID.randomUUID().toString().replace("-", "");
  private final String beaconUser;

  private volatile JobContext jobContext;
  private volatile ServerSocket serverSocket;
  private volatile Socket pendingClient;
  private volatile Socket viewer;
  private long viewerGeneration;
  private boolean viewerAttachDelivered;
  private boolean viewerDetachSent;
  private boolean targetTerminated;
  private boolean terminalStatusPublished;
  private boolean jobStopping;
  private boolean shutdownSent;

  VncBridgeJob(VncCommandConfiguration configuration, CommandContext commandContext) {
    this(configuration, commandContext, null);
  }

  VncBridgeJob(
      VncCommandConfiguration configuration,
      CommandContext commandContext,
      String beaconUser) {
    this(configuration, bytes -> commandContext.updateCommandWithFastTrack(
        bytes, FAST_TRACK_OPTIONS), beaconUser);
  }

  VncBridgeJob(VncCommandConfiguration configuration, FastTrackSender sender) {
    this(configuration, sender, null);
  }

  VncBridgeJob(
      VncCommandConfiguration configuration, FastTrackSender sender, String beaconUser) {
    this.configuration = configuration;
    this.sender = sender;
    // Shown in the viewer header; null when the beacon reported no user.
    this.beaconUser = beaconUser == null || beaconUser.isBlank() ? null : beaconUser;
  }

  void bind() throws IOException {
    if (closed.get()) {
      throw new IOException("VNC bridge is closed");
    }
    InetAddress address = InetAddress.getByName(configuration.bindAddress());
    ServerSocket socket = new ServerSocket();
    boolean owned = true;
    try {
      socket.setReuseAddress(false);
      socket.bind(new InetSocketAddress(address, configuration.port()), 1);
      serverSocket = socket;
      owned = false;
    } finally {
      if (owned) {
        try {
          socket.close();
        } catch (IOException ignored) {
        }
      }
    }
  }

  void start() throws IOException {
    ServerSocket current = serverSocket;
    if (current == null || current.isClosed() || closed.get()) {
      throw new IOException("VNC listener was not bound");
    }
    try {
      startWorker("vnc-accept-" + configuration.port(), this::acceptLoop);
      updateStatus(JobStatus.RUNNING,
          JobMessage.ofInfo("VNC tunnel listening at " + endpoint()
              + "; Web UI: " + webEndpoint()));
    } catch (RuntimeException error) {
      closeAndJoin();
      throw new IOException("Unable to start the VNC listener worker", error);
    }
  }

  String endpoint() {
    String host = configuration.bindAddress();
    return host.indexOf(':') >= 0 ? "[" + host + "]:" + configuration.port()
        : host + ":" + configuration.port();
  }

  String webEndpoint() {
    if (configuration.bindAddress().equals("0.0.0.0")
        || configuration.bindAddress().equals("::")) {
      return "http://<Tuoni-server-IP>:" + configuration.port() + "/";
    }
    return "http://" + endpoint() + "/";
  }

  /** Copy one target DATA record into the active viewer's bounded queue, if any. */
  void forwardTargetData(ByteBuffer payload) {
    ByteBuffer input = payload.asReadOnlyBuffer();
    if (!input.hasRemaining() || closed.get()) {
      return;
    }
    byte[] bytes = new byte[input.remaining()];
    input.get(bytes);

    Socket slowViewer = null;
    synchronized (lifecycleLock) {
      if (closed.get() || jobStopping || targetTerminated || viewer == null
          || !viewerAttachDelivered) {
        return; // A bounded in-flight result may arrive after DETACH.
      }
      if (!outbound.offer(new OutboundChunk(viewerGeneration, bytes))) {
        slowViewer = viewer;
      }
    }
    if (slowViewer != null) {
      disconnectViewer(slowViewer, "VNC viewer output queue exceeded its bound");
    }
  }

  /** Initialization rollback: the native command has not been started. */
  void closeAndJoin() {
    requestClose();
    joinWorkers();
  }

  /** Host command terminal cleanup. This never sends SHUTDOWN or DETACH. */
  void targetTerminatedAndJoin() {
    targetTerminatedAndJoin(null, null);
  }

  void targetTerminatedAndJoin(JobStatus status, JobMessage message) {
    boolean publishStatus = false;
    synchronized (lifecycleLock) {
      targetTerminated = true;
      if (status != null && message != null && !terminalStatusPublished) {
        terminalStatusPublished = true;
        publishStatus = true;
      }
    }
    requestClose();
    // An already-entered FastTrack call may still own sendLock. Closing local
    // resources first unblocks all other bridge workers; this barrier prevents
    // a late application update after terminal cleanup returns.
    synchronized (sendLock) {
      // Ordering barrier only.
    }
    joinWorkers();
    if (publishStatus) {
      updateStatus(status, message);
    }
  }

  @Override
  public String getName() {
    return "Beacon VNC bridge on " + endpoint();
  }

  @Override
  public List<? extends JobResource> getOpenResources() {
    return closed.get() ? List.of() : List.of(JobResource.ofPort(configuration.port()));
  }

  /** Job stop is the sole Java lifecycle path that asks the native command to finish. */
  @Override
  public void forceStop() {
    boolean initiated;
    synchronized (lifecycleLock) {
      initiated = !jobStopping && !targetTerminated;
      jobStopping = true;
    }
    requestClose();
    joinWorkers();
    if (initiated) {
      ShutdownAttempt shutdown = sendShutdownOnce();
      if (shutdown.attempted()) {
        if (shutdown.delivered()) {
          boolean publishRunning;
          synchronized (lifecycleLock) {
            publishRunning = !targetTerminated && !terminalStatusPublished;
          }
          if (publishRunning) {
            addMessage(JobMessage.ofInfo(
                "VNC shutdown requested; awaiting command completion"));
          }
        } else {
          boolean publishFailure;
          synchronized (lifecycleLock) {
            publishFailure = !terminalStatusPublished;
            terminalStatusPublished = true;
          }
          if (publishFailure) {
            updateStatus(JobStatus.FAILED,
                JobMessage.ofError("Unable to deliver VNC SHUTDOWN", shutdown.error()));
          }
        }
      }
    }
  }

  @Override
  public boolean join(long timeout, TimeUnit timeUnit) {
    long remaining = timeUnit.toNanos(timeout);
    long deadline = System.nanoTime() + remaining;
    try {
      while (true) {
        Thread[] snapshot = workerSnapshot();
        if (snapshot.length == 0) {
          return true;
        }
        for (Thread worker : snapshot) {
          if (worker == Thread.currentThread()) {
            continue;
          }
          while (worker.isAlive() && remaining > 0) {
            long millis = TimeUnit.NANOSECONDS.toMillis(remaining);
            int nanos = (int) (remaining - TimeUnit.MILLISECONDS.toNanos(millis));
            worker.join(millis, nanos);
            remaining = deadline - System.nanoTime();
          }
          if (worker.isAlive()) {
            return false;
          }
        }
        remaining = deadline - System.nanoTime();
        if (remaining <= 0 && workerSnapshot().length != 0) {
          return false;
        }
      }
    } catch (InterruptedException error) {
      Thread.currentThread().interrupt();
      return false;
    }
  }

  @Override
  public void init(long jobId, JobContext jobContext) {
    this.jobContext = jobContext;
  }

  private void acceptLoop() {
    while (!closed.get()) {
      Socket socket;
      try {
        socket = serverSocket.accept();
      } catch (IOException error) {
        if (!closed.get()) {
          stopAfterBridgeFailure(error);
        }
        return;
      }
      if (!trackPending(socket)) {
        closeQuietly(socket);
        return;
      }
      try {
        VncWebSocket.Client client = VncWebSocket.negotiate(socket, webToken, beaconUser);
        clearPending(socket);
        if (client.kind() == VncWebSocket.Kind.HTTP_COMPLETE) {
          closeQuietly(socket);
          continue;
        }
        runViewer(socket, client.input(), client.kind() == VncWebSocket.Kind.WEB_SOCKET);
      } catch (Exception ignored) {
        // Invalid/abandoned HTTP and WebSocket clients are local endpoint
        // failures and do not terminate the target-side command.
        closeQuietly(socket);
      } finally {
        clearPending(socket);
      }
    }
  }

  private void runViewer(Socket socket, InputStream input, boolean webSocket) {
    Thread writer = null;
    long generation = -1;
    try {
      socket.setTcpNoDelay(true);
      socket.setKeepAlive(true);
      synchronized (lifecycleLock) {
        if (closed.get() || jobStopping || targetTerminated) {
          socket.close();
          return;
        }
        viewer = socket;
        generation = ++viewerGeneration;
        viewerAttachDelivered = false;
        viewerDetachSent = false;
        outbound.clear();
      }

      final long selectedGeneration = generation;
      writer = startWorker("vnc-writer-" + configuration.port(),
          () -> writeToViewer(socket, selectedGeneration, webSocket));
      try {
        sendViewerAttach(socket, generation);
      } catch (Exception error) {
        recordBridgeFailure(new IOException("Unable to deliver VNC ATTACH", error));
        return;
      }
      addMessage(JobMessage.ofInfo((webSocket ? "Web VNC viewer" : "VNC viewer")
          + " attached to " + endpoint()));

      if (webSocket) {
        OutputStream output = socket.getOutputStream();
        VncWebSocket.readMessages(input, output, viewerOutputLock, bytes -> {
          for (int offset = 0; offset < bytes.length; offset += SOCKET_CHUNK_BYTES) {
            int count = Math.min(SOCKET_CHUNK_BYTES, bytes.length - offset);
            try {
              sendViewerData(socket, selectedGeneration,
                  ByteBuffer.wrap(bytes, offset, count).slice());
            } catch (Exception error) {
              recordBridgeFailure(new IOException("Unable to deliver VNC DATA", error));
              throw error;
            }
          }
        });
        disconnectViewer(socket, "Web VNC viewer disconnected");
        return;
      }

      byte[] buffer = new byte[SOCKET_CHUNK_BYTES];
      while (!closed.get()) {
        int count = input.read(buffer);
        if (count < 0) {
          disconnectViewer(socket, "VNC viewer disconnected");
          break;
        }
        if (count == 0) {
          continue;
        }
        try {
          sendViewerData(socket, generation, ByteBuffer.wrap(buffer, 0, count).slice());
        } catch (Exception error) {
          recordBridgeFailure(new IOException("Unable to deliver VNC DATA", error));
          break;
        }
      }
    } catch (Exception error) {
      if (!closed.get()) {
        disconnectViewer(socket, "VNC viewer session ended: " + safeMessage(error));
      }
    } finally {
      disconnectViewer(socket, null);
      if (writer != null) {
        joinThread(writer);
      }
      synchronized (sendLock) {
        // Ensure a concurrent DETACH attempt records its outcome before this
        // per-viewer completion owner decides whether the bridge can continue.
      }
      Exception fatal = bridgeFailure.getAndSet(null);
      if (fatal != null && !closed.get()) {
        stopAfterBridgeFailure(fatal);
      }
    }
  }

  private void writeToViewer(Socket socket, long generation, boolean webSocket) {
    try {
      OutputStream output = socket.getOutputStream();
      while (!closed.get()) {
        OutboundChunk chunk = outbound.take();
        if (chunk == WRITER_STOP) {
          return;
        }
        if (chunk.viewerGeneration() != generation) {
          continue;
        }
        synchronized (viewerOutputLock) {
          if (webSocket) {
            VncWebSocket.writeBinary(output, chunk.bytes());
          } else {
            output.write(chunk.bytes());
          }
          output.flush();
        }
      }
    } catch (InterruptedException error) {
      Thread.currentThread().interrupt();
    } catch (IOException error) {
      if (!closed.get()) {
        disconnectViewer(socket, "Unable to relay target VNC output");
      }
    }
  }

  /** Ends only the selected viewer; the persistent listener remains available. */
  private void disconnectViewer(Socket socket, String reason) {
    boolean changed = false;
    boolean sendDetach = false;
    boolean detachFailure = false;
    synchronized (sendLock) {
      synchronized (lifecycleLock) {
        if (viewer != socket) {
          return;
        }
        if (viewerAttachDelivered && !viewerDetachSent && !closed.get()
            && !jobStopping && !targetTerminated) {
          viewerDetachSent = true;
          sendDetach = true;
        }
        viewerAttachDelivered = false;
        viewer = null;
        outbound.clear();
        outbound.offer(WRITER_STOP);
        changed = true;
      }
      try {
        socket.close();
      } catch (IOException ignored) {
      }
      // Keep the send ordering barrier until the DETACH result has been recorded;
      // the accept owner cannot advance to another viewer first.
      detachFailure = sendDetach && !sendViewerDetach();
    }
    if (changed && !closed.get()) {
      String message = reason == null ? "VNC viewer detached; awaiting another viewer" : reason;
      if (!detachFailure) {
        addMessage(JobMessage.ofInfo(message));
      }
    }
  }

  private Thread startWorker(String name, Runnable operation) {
    final Thread[] holder = new Thread[1];
    Thread worker = new Thread(() -> {
      try {
        operation.run();
      } finally {
        synchronized (workersLock) {
          workers.remove(holder[0]);
        }
      }
    }, name);
    holder[0] = worker;
    synchronized (workersLock) {
      if (closed.get()) {
        throw new IllegalStateException("VNC bridge is closed");
      }
      workers.add(worker);
      worker.start();
    }
    return worker;
  }

  private void sendViewerAttach(Socket socket, long generation) throws Exception {
    ByteBuffer record = VncRelayCodec.encode(VncRelayCodec.TYPE_ATTACH, ByteBuffer.allocate(0));
    synchronized (sendLock) {
      synchronized (lifecycleLock) {
        if (closed.get() || viewer != socket || viewerGeneration != generation
            || jobStopping || targetTerminated) {
          throw new IOException("VNC viewer session closed during ATTACH");
        }
        viewerAttachDelivered = true;
      }
      try {
        sender.send(record);
      } catch (Exception error) {
        synchronized (lifecycleLock) {
          if (viewer == socket && viewerGeneration == generation) {
            viewerAttachDelivered = false;
          }
        }
        throw error;
      }
    }
  }

  private void sendViewerData(Socket socket, long generation, ByteBuffer value) throws Exception {
    ByteBuffer record = VncRelayCodec.encode(VncRelayCodec.TYPE_DATA, value);
    synchronized (sendLock) {
      synchronized (lifecycleLock) {
        if (closed.get() || viewer != socket || viewerGeneration != generation
            || !viewerAttachDelivered || jobStopping || targetTerminated) {
          throw new IOException("VNC viewer session closed during DATA");
        }
      }
      sender.send(record);
    }
  }

  private boolean sendViewerDetach() {
    ByteBuffer record = VncRelayCodec.encode(VncRelayCodec.TYPE_DETACH, ByteBuffer.allocate(0));
    synchronized (sendLock) {
      synchronized (lifecycleLock) {
        if (targetTerminated || jobStopping || shutdownSent) {
          return true;
        }
      }
      try {
        sender.send(record);
        return true;
      } catch (Exception error) {
        recordBridgeFailure(new IOException("Unable to deliver VNC DETACH", error));
        return false;
      }
    }
  }

  private ShutdownAttempt sendShutdownOnce() {
    ByteBuffer record = VncRelayCodec.encode(VncRelayCodec.TYPE_SHUTDOWN, ByteBuffer.allocate(0));
    synchronized (sendLock) {
      synchronized (lifecycleLock) {
        if (targetTerminated || shutdownSent) {
          return new ShutdownAttempt(false, false, null);
        }
        shutdownSent = true;
      }
      try {
        sender.send(record);
        return new ShutdownAttempt(true, true, null);
      } catch (Exception error) {
        return new ShutdownAttempt(true, false, error);
      }
    }
  }

  private void recordBridgeFailure(Exception error) {
    bridgeFailure.compareAndSet(null, error);
  }

  private void stopAfterBridgeFailure(Exception error) {
    synchronized (lifecycleLock) {
      if (jobStopping || targetTerminated) {
        return;
      }
      jobStopping = true;
      terminalStatusPublished = true;
    }
    requestClose();
    joinWorkers();
    ShutdownAttempt shutdown = sendShutdownOnce();
    if (shutdown.attempted() && !shutdown.delivered()) {
      updateStatus(JobStatus.FAILED,
          JobMessage.ofError("VNC bridge failed and SHUTDOWN delivery failed", shutdown.error()));
    } else {
      updateStatus(JobStatus.FAILED, JobMessage.ofError("VNC bridge failed", error));
    }
  }

  private void requestClose() {
    ServerSocket listener;
    Socket pending;
    Socket socket;
    synchronized (lifecycleLock) {
      if (!closed.compareAndSet(false, true)) {
        return;
      }
      listener = serverSocket;
      pending = pendingClient;
      pendingClient = null;
      socket = viewer;
      viewerAttachDelivered = false;
      viewer = null;
      outbound.clear();
      outbound.offer(WRITER_STOP);
    }
    closeQuietly(listener);
    closeQuietly(pending);
    closeQuietly(socket);
    for (Thread worker : workerSnapshot()) {
      if (worker != Thread.currentThread()) {
        worker.interrupt();
      }
    }
  }

  private void joinWorkers() {
    boolean interrupted = false;
    while (true) {
      Thread[] snapshot = workerSnapshot();
      if (snapshot.length == 0) {
        break;
      }
      for (Thread worker : snapshot) {
        if (worker == Thread.currentThread()) {
          continue;
        }
        while (worker.isAlive()) {
          try {
            worker.join();
          } catch (InterruptedException error) {
            interrupted = true;
          }
        }
      }
      if (snapshot.length == 1 && snapshot[0] == Thread.currentThread()) {
        break;
      }
    }
    if (interrupted) {
      Thread.currentThread().interrupt();
    }
  }

  private static void joinThread(Thread worker) {
    boolean interrupted = false;
    while (worker.isAlive()) {
      try {
        worker.join();
      } catch (InterruptedException error) {
        interrupted = true;
      }
    }
    if (interrupted) {
      Thread.currentThread().interrupt();
    }
  }

  private Thread[] workerSnapshot() {
    synchronized (workersLock) {
      return workers.toArray(Thread[]::new);
    }
  }

  private boolean trackPending(Socket socket) {
    synchronized (lifecycleLock) {
      if (closed.get() || jobStopping || targetTerminated) {
        return false;
      }
      pendingClient = socket;
      return true;
    }
  }

  private void clearPending(Socket socket) {
    synchronized (lifecycleLock) {
      if (pendingClient == socket) {
        pendingClient = null;
      }
    }
  }

  private static void closeQuietly(AutoCloseable resource) {
    if (resource != null) {
      try {
        resource.close();
      } catch (Exception ignored) {
      }
    }
  }

  private void updateStatus(JobStatus status, JobMessage message) {
    JobContext context = jobContext;
    if (context != null) {
      try {
        context.updateJobStatus(status, message);
      } catch (RuntimeException ignored) {
        // Job presentation failure must not strand or resurrect bridge workers.
      }
    }
  }

  private void addMessage(JobMessage message) {
    JobContext context = jobContext;
    if (context != null) {
      try {
        context.addJobMessage(message);
      } catch (RuntimeException ignored) {
        // Informational presentation is independent of bridge ownership.
      }
    }
  }

  private static String safeMessage(Exception error) {
    String message = error.getMessage();
    return message == null || message.isBlank() ? error.getClass().getSimpleName() : message;
  }
}
