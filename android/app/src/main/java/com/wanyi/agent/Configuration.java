package com.wanyi.agent;

/**
 * The agent's configuration, mirroring {@code agent::android_app::Configuration}.
 *
 * <p>Plain Java getters only: the JNI layer reads this class by method call,
 * so renaming a field is safe as long as the getter keeps its name and type.
 * Kept in Java rather than Kotlin so the native boundary has one stable,
 * javac-verified shape.
 */
public final class Configuration {
    private String providerName = "";
    private String apiKey = "";
    private boolean requiresApiKey = true;
    private String model = "";
    private String baseUrl = "";
    private String routerModel = "";
    private boolean supportsVision = false;
    private boolean useOpenAiApi = false;

    private String deviceId = "";
    private String deviceName = "";
    /** Empty keeps tasks in memory for this run. */
    private String databasePath = "";
    private boolean confirmClipboard = true;
    private boolean memoryTools = true;
    /** 0 picks 90 s with a model and 2 s for the offline stub. */
    private int waitTimeoutMs = 0;
    private int approvalTimeoutMs = 0;

    private boolean linkEnabled = false;
    /** Empty: the app supplies an address from NsdManager. */
    private String linkHost = "";
    private int linkPort = 0;
    private String linkPairCode = "";
    /** Empty keeps pairings in memory only. */
    private String linkStatePath = "";

    public String getProviderName() { return providerName; }
    public String getApiKey() { return apiKey; }
    public boolean getRequiresApiKey() { return requiresApiKey; }
    public String getModel() { return model; }
    public String getBaseUrl() { return baseUrl; }
    public String getRouterModel() { return routerModel; }
    public boolean getSupportsVision() { return supportsVision; }
    public boolean getUseOpenAiApi() { return useOpenAiApi; }
    public String getDeviceId() { return deviceId; }
    public String getDeviceName() { return deviceName; }
    public String getDatabasePath() { return databasePath; }
    public boolean getConfirmClipboard() { return confirmClipboard; }
    public boolean getMemoryTools() { return memoryTools; }
    public int getWaitTimeoutMs() { return waitTimeoutMs; }
    public int getApprovalTimeoutMs() { return approvalTimeoutMs; }
    public boolean getLinkEnabled() { return linkEnabled; }
    public String getLinkHost() { return linkHost; }
    public int getLinkPort() { return linkPort; }
    public String getLinkPairCode() { return linkPairCode; }
    public String getLinkStatePath() { return linkStatePath; }

    // Setters return this so a builder-style chain reads well in Kotlin.
    public Configuration providerName(String value) { providerName = nonNull(value); return this; }
    public Configuration apiKey(String value) { apiKey = nonNull(value); return this; }
    public Configuration requiresApiKey(boolean value) { requiresApiKey = value; return this; }
    public Configuration model(String value) { model = nonNull(value); return this; }
    public Configuration baseUrl(String value) { baseUrl = nonNull(value); return this; }
    public Configuration routerModel(String value) { routerModel = nonNull(value); return this; }
    public Configuration supportsVision(boolean value) { supportsVision = value; return this; }
    public Configuration useOpenAiApi(boolean value) { useOpenAiApi = value; return this; }
    public Configuration deviceId(String value) { deviceId = nonNull(value); return this; }
    public Configuration deviceName(String value) { deviceName = nonNull(value); return this; }
    public Configuration databasePath(String value) { databasePath = nonNull(value); return this; }
    public Configuration confirmClipboard(boolean value) { confirmClipboard = value; return this; }
    public Configuration memoryTools(boolean value) { memoryTools = value; return this; }
    public Configuration waitTimeoutMs(int value) { waitTimeoutMs = value; return this; }
    public Configuration approvalTimeoutMs(int value) { approvalTimeoutMs = value; return this; }
    public Configuration linkEnabled(boolean value) { linkEnabled = value; return this; }
    public Configuration linkHost(String value) { linkHost = nonNull(value); return this; }
    public Configuration linkPort(int value) { linkPort = value; return this; }
    public Configuration linkPairCode(String value) { linkPairCode = nonNull(value); return this; }
    public Configuration linkStatePath(String value) { linkStatePath = nonNull(value); return this; }

    private static String nonNull(String value) { return value == null ? "" : value; }
}
