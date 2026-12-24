#include "mqtttransport.h"

#include "command.h"
#include "managementcard.h"
#include "payload.h"

#include <nlohmann/json.hpp>

#include <algorithm>

#ifndef PHI_MQTT_VERSION
#define PHI_MQTT_VERSION "0"
#endif

namespace phi::endpoint {

using namespace phicore::transport;
using Json = nlohmann::json;

namespace {

constexpr const char *kPluginType = "mqtt";
constexpr const char *kTopicHello = "sync.hello.get";
constexpr const char *kTopicAdaptersList = "cmd.adapters.list";
constexpr const char *kTopicRoomsList = "cmd.rooms.list";
constexpr const char *kTopicScenesList = "cmd.scenes.list";
constexpr const char *kTopicDevicesList = "cmd.devices.list";
constexpr const char *kTopicChannelInvoke = "cmd.channel.invoke";
constexpr const char *kTopicSceneInvoke = "cmd.scene.invoke";
constexpr const char *kTopicBrokerCredentials = "cmd.host.broker.credentials";
// The runtime override core keeps for a transport (the layer between the shipped config and the
// tenant's): the settings form reads it and writes the whole object back.
constexpr const char *kTopicConfigGet = "cmd.transport.config.get";
constexpr const char *kTopicConfigSet = "cmd.transport.config.set";
// The backend phi-hostd mints the broker account for: kind `mqtt`, id `main`
// (share/intent-backend-mqtt.json).
constexpr const char *kBackendName = "mqtt@main";

// Events held back until the first list is in; past this, one full resync.
constexpr std::size_t kMaxEarlyEvents = 5000;
constexpr std::chrono::seconds kRetryCore{10};
constexpr std::chrono::seconds kRetryCredentials{30};
// Core announces a scene that changes or goes away; the list is still read
// again now and then.
constexpr std::chrono::seconds kSceneRefresh{60};
// Many device changes arrive in a burst (an adapter reconnecting); the
// description of the whole house is said once after it.
constexpr std::chrono::milliseconds kBridgeDebounce{250};
// How long the sweep listens for the broker's retained topics after the first connect.
constexpr std::chrono::milliseconds kSweepWindow{2000};
// A sweep that is not answered by now (the line broke) is told to the person, not waited for.
constexpr std::chrono::seconds kSweepActionTimeout{12};

// The broker's ACL is the credential here, the argument the Matter bridge's
// fabrics and the voice satellites' household key make: a writer on the
// endpoint's topics was admitted by whoever configured the broker. Honest only
// while the broker's writers are the box's own accounts or a broker the
// household configured itself.
CallerIdentity mqttIdentity()
{
    CallerIdentity caller;
    caller.kind = CallerIdentity::Kind::TrustedLocal;
    caller.clientId = "mqtt";
    return caller;
}

std::string textOf(const Json &j, const char *key)
{
    const auto it = j.find(key);
    if (it == j.end()) return {};
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<std::int64_t>());
    return {};
}

std::string errorTextOf(const Json &payload)
{
    const auto it = payload.find("error");
    if (it == payload.end() || it->is_null()) return {};
    if (it->is_string()) return it->get<std::string>();
    if (it->is_object()) {
        const auto m = it->find("message");
        if (m != it->end() && m->is_string()) return m->get<std::string>();
    }
    return {};
}

} // namespace

MqttTransport::MqttTransport() = default;

MqttTransport::~MqttTransport()
{
    // core stops a transport before it deletes it; this covers a plugin dropped without that.
    m_running = false;
    m_link.reset();
}

std::string MqttTransport::pluginType() const { return kPluginType; }
std::string MqttTransport::displayName() const { return "MQTT endpoint"; }
std::string MqttTransport::description() const
{
    return "phi's devices, channels, rooms and scenes on an MQTT broker, and commands from it";
}

void MqttTransport::logInfo(std::string_view ctx, std::string_view message, ScalarList params) const
{
    writeLog(LogLevel::Info, makeCategory(LogCategory::Transport), message, std::move(params), ctx);
}

void MqttTransport::logWarn(std::string_view ctx, std::string_view message, ScalarList params) const
{
    writeLog(LogLevel::Warn, makeCategory(LogCategory::Transport), message, std::move(params), ctx);
}

// --- lifecycle ---------------------------------------------------------------

bool MqttTransport::start(std::string_view configJson, std::string *errorString)
{
    if (m_running) stop();
    std::string error;
    if (!parseConfig(configJson, &m_config, &error)) {
        if (errorString) *errorString = std::move(error);
        return false;
    }
    m_topics = Topics(m_config.baseTopic);
    m_discovery = DiscoveryContext();
    m_discovery.topics = m_topics;
    m_discovery.prefix = m_config.discovery.prefix;
    m_discovery.version = PHI_MQTT_VERSION;
    m_sweep.reset();
    m_sweepActionId = 0;
    m_sweepActionTimeout.reset();
    m_swept = false;
    m_discoveryRepublish.reset();
    m_model = Model();
    m_model.setConfig(m_config);
    m_retained = Retained();
    m_pending.clear();
    m_earlyEvents.clear();
    m_earlyOverflow = false;
    m_syncTouched = Touched();
    m_synced = false;
    m_haveHello = false;
    m_running = true;
    // The world is pulled once the loop is back: start() has core waiting.
    m_bootstrap = runtimeLoop()->timerAfter(std::chrono::milliseconds(50), [this]() { bootstrap(); });
    logInfo("mqtt.start", "MQTT endpoint started on base topic %1%2",
            {Scalar{m_config.baseTopic}, Scalar{std::string(m_config.readOnly ? ", read-only" : "")}});
    return true;
}

void MqttTransport::stop()
{
    if (!m_running && !m_link) return;
    m_running = false;
    settleActions();
    m_bootstrap.reset();
    m_credentialsRetry.reset();
    m_bridgeTimer.reset();
    m_sceneRefresh.reset();
    m_discoveryRepublish.reset();
    m_sweep.reset();
    m_sweepActionTimeout.reset();
    m_link.reset(); // says "offline" on the way out
    m_pending.clear();
    m_earlyEvents.clear();
}

// --- the house from core ------------------------------------------------------

void MqttTransport::bootstrap()
{
    m_bootstrap.reset();
    if (!m_running) return;
    if (!m_haveHello) {
        // Which instance this is: topics and ids that must stay unique across boxes use it later.
        const SyncResult r = callCoreSync(kTopicHello, "{}", 1500, mqttIdentity());
        if (!r.accepted) {
            logWarn("mqtt.sync", "sync.hello.get refused: %1",
                    {Scalar{r.error ? r.error->message : std::string("no reason")}});
            m_bootstrap = runtimeLoop()->timerAfter(kRetryCore, [this]() { bootstrap(); });
            return;
        }
        const Json hello = Json::parse(r.payloadJson, nullptr, false);
        if (hello.is_object()) {
            m_tenant = textOf(hello, "tenant");
            m_instance = textOf(hello, "instanceLabel");
        }
        m_haveHello = true;
        // Hostname and tenant: stable where the instance label is free text, and unique per box.
        m_discovery.boxId = boxIdFor(currentHostname(), m_tenant);
    }
    startSync();
}

void MqttTransport::retryBootstrap()
{
    m_bootstrap = runtimeLoop()->timerAfter(kRetryCore, [this]() { bootstrap(); });
}

// adapters, rooms, scenes, then devices: the devices answer last, so what
// they name is already known when they land.
void MqttTransport::startSync()
{
    request(PendingKind::Adapters);
}

void MqttTransport::request(PendingKind kind)
{
    const char *topic = kTopicAdaptersList;
    switch (kind) {
    case PendingKind::Adapters: topic = kTopicAdaptersList; break;
    case PendingKind::Rooms: topic = kTopicRoomsList; break;
    case PendingKind::Scenes:
    case PendingKind::ScenesRefresh: topic = kTopicScenesList; break;
    case PendingKind::Devices: topic = kTopicDevicesList; break;
    default: return;
    }
    const AsyncResult r = callCoreAsync(topic, "{}", mqttIdentity());
    if (!r.accepted) {
        logWarn("mqtt.sync", "%1 refused: %2", {Scalar{std::string(topic)}, Scalar{r.error ? r.error->message : std::string("no reason")}});
        if (kind != PendingKind::ScenesRefresh) retryBootstrap();
        return;
    }
    m_pending[r.cmdId] = Pending{kind};
}

void MqttTransport::onCoreAsyncResult(CmdId cmdId, std::string_view payloadJson)
{
    const auto it = m_pending.find(cmdId);
    if (it == m_pending.end()) return;
    const Pending pending = it->second;
    m_pending.erase(it);
    if (!m_running) {
        failAction(pending.action, "The transport stopped before core answered", status::kFailure);
        return;
    }
    const Json payload = Json::parse(payloadJson, nullptr, false);
    if (!payload.is_object()) {
        failAction(pending.action, "Core's answer was not understood", status::kFailure);
        return;
    }
    try {
        switch (pending.kind) {
        case PendingKind::Adapters:
            m_syncTouched.merge(m_model.applyAdapters(payload.value("adapters", Json::array())));
            request(PendingKind::Rooms);
            break;
        case PendingKind::Rooms:
            m_syncTouched.merge(m_model.applyRooms(payload.value("rooms", Json::array())));
            request(PendingKind::Scenes);
            break;
        case PendingKind::Scenes:
            m_syncTouched.merge(m_model.applyScenes(payload.value("scenes", Json::array())));
            request(PendingKind::Devices);
            break;
        case PendingKind::ScenesRefresh:
            refresh(m_model.applyScenes(payload.value("scenes", Json::array())));
            break;
        case PendingKind::Devices:
            m_syncTouched.merge(m_model.applyDevices(payload.value("devices", Json::array())));
            onSynced();
            break;
        case PendingKind::Credentials:
            onBrokerCredentials(payload);
            break;
        case PendingKind::ChannelInvoke:
        case PendingKind::SceneInvoke:
            onInvokeResult(pending, payload);
            break;
        case PendingKind::ConfigGet:
            onConfigRead(pending, payload);
            break;
        case PendingKind::ConfigSet:
            if (payload.value("status", 0) != 0) {
                const std::string detail = errorTextOf(payload);
                failAction(pending.action, "Core did not save the settings" + (detail.empty() ? std::string() : ": " + detail),
                           status::kFailure);
            } else {
                completeAction(pending.action, makeActionResultText("Saved; the transport restarts."));
            }
            break;
        }
    } catch (const Json::exception &e) {
        failAction(pending.action, "Core's answer was not understood", status::kFailure);
        logWarn("mqtt.sync", "An answer from core was not understood: %1", {Scalar{std::string(e.what())}});
    }
}

void MqttTransport::onSynced()
{
    const bool first = !m_synced;
    Touched touched;
    touched.merge(m_syncTouched);
    m_syncTouched = Touched();
    refresh(touched);
    refreshBridge();
    m_synced = true;
    logInfo("mqtt.sync", "MQTT endpoint serves %1 device(s), %2 room(s), %3 scene(s)",
            {Scalar{static_cast<std::int64_t>(m_model.devices().size())},
             Scalar{static_cast<std::int64_t>(m_model.rooms().size())},
             Scalar{static_cast<std::int64_t>(m_model.scenes().size())}});
    if (!first) return;
    replayEarlyEvents();
    m_sceneRefresh = runtimeLoop()->timerEvery(std::chrono::duration_cast<std::chrono::milliseconds>(kSceneRefresh), [this]() {
        if (m_running && m_synced) request(PendingKind::ScenesRefresh);
    });
    // The broker only now: whoever reads "online" finds the house complete.
    if (m_config.broker) {
        BrokerLink::Account account;
        account.host = m_config.broker->host;
        account.port = m_config.broker->port;
        account.username = m_config.broker->username;
        account.password = m_config.broker->password;
        account.tls = m_config.broker->tls;
        account.caFile = m_config.broker->caFile;
        startLink(std::move(account));
    } else {
        requestBrokerAccount();
    }
}

void MqttTransport::replayEarlyEvents()
{
    std::vector<std::pair<std::string, Json>> early;
    early.swap(m_earlyEvents);
    for (const auto &[topic, payload] : early) {
        try {
            handleEvent(topic, payload);
        } catch (const Json::exception &e) {
            logWarn("mqtt.event", "An event from core was not understood: %1", {Scalar{std::string(e.what())}});
        }
    }
    if (m_earlyOverflow) {
        m_earlyOverflow = false;
        startSync();
    }
}

// --- the broker account --------------------------------------------------------

void MqttTransport::requestBrokerAccount()
{
    m_credentialsRetry.reset();
    if (!m_running) return;
    const AsyncResult r = callCoreAsync(kTopicBrokerCredentials, "{}", mqttIdentity());
    if (!r.accepted) {
        logWarn("mqtt.broker", "cmd.host.broker.credentials refused: %1",
                {Scalar{r.error ? r.error->message : std::string("no reason")}});
        m_credentialsRetry = runtimeLoop()->timerAfter(kRetryCredentials, [this]() { requestBrokerAccount(); });
        return;
    }
    m_pending[r.cmdId] = Pending{PendingKind::Credentials};
}

void MqttTransport::onBrokerCredentials(const Json &payload)
{
    BrokerLink::Account account;
    bool found = false;
    if (const auto it = payload.find("credentials"); it != payload.end() && it->is_array()) {
        for (const Json &c : *it) {
            if (!c.is_object() || textOf(c, "backend") != kBackendName) continue;
            account.username = textOf(c, "username");
            account.password = textOf(c, "password");
            found = !account.username.empty();
        }
    }
    if (!found) {
        // The backend intent is applied by phi-hostd after the package lands; ask again later.
        logInfo("mqtt.broker", "No broker account for %1 yet", {Scalar{std::string(kBackendName)}});
        m_credentialsRetry = runtimeLoop()->timerAfter(kRetryCredentials, [this]() { requestBrokerAccount(); });
        return;
    }
    startLink(std::move(account));
}

void MqttTransport::brokerLog(int level, const std::string &text) const
{
    // 1 debug, 2 info, 3 warn
    writeLog(static_cast<LogLevel>(level + 1), makeCategory(LogCategory::Transport), "%1", {Scalar{text}}, "mqtt.broker");
}

void MqttTransport::startLink(BrokerLink::Account account)
{
    m_account = account;
    m_link = std::make_unique<BrokerLink>(runtimeLoop(), [this](int level, const std::string &text) { brokerLog(level, text); });
    m_link->onConnected([this]() {
        send(m_retained.replayAll());
        if (!m_swept) startSweep();
    });
    m_link->onDisconnected([this]() { m_retained.setOffline(); });
    m_link->onMessage([this](const phi::runtime::mqtt::Message &m) { onBrokerMessage(m); });
    BrokerLink::Options options;
    options.stateTopic = m_topics.bridgeState();
    // A read-only endpoint listens to no command. Home Assistant's status is not one: it only asks for the discovery again.
    if (!m_config.readOnly) options.subscriptions = m_topics.subscriptions();
    if (m_config.discovery.homeAssistant) options.subscriptions.push_back(statusTopic(m_config.discovery.prefix));
    m_link->start(std::move(account), std::move(options));
}

// --- core events ---------------------------------------------------------------

void MqttTransport::onCoreEvent(std::string_view topic, std::string_view payloadJson)
{
    if (!m_running) return;
    static const char *const handled[] = {
        "event.device.added", "event.device.changed", "event.device.removed", "event.channel.stateChanged",
        "event.adapter.added", "event.adapter.updated", "event.adapter.removed", "event.adapter.connectionStateChanged",
        "event.room.updated", "event.room.removed", "event.scene.updated", "event.scene.removed",
    };
    if (std::none_of(std::begin(handled), std::end(handled), [&](const char *t) { return topic == t; })) return;
    const Json payload = Json::parse(payloadJson, nullptr, false);
    if (!payload.is_object()) return;
    // Until the first lists are in, what an event updates is not here yet; it
    // is replayed afterwards, in order.
    if (!m_synced) {
        if (m_earlyEvents.size() < kMaxEarlyEvents) m_earlyEvents.emplace_back(std::string(topic), payload);
        else m_earlyOverflow = true;
        return;
    }
    try {
        handleEvent(topic, payload);
    } catch (const Json::exception &e) {
        logWarn("mqtt.event", "An event from core was not understood: %1", {Scalar{std::string(e.what())}});
    }
}

void MqttTransport::handleEvent(std::string_view topic, const Json &payload)
{
    const auto object = [&](const char *key) -> Json {
        const auto it = payload.find(key);
        return it != payload.end() && it->is_object() ? *it : Json();
    };

    if (topic == "event.channel.stateChanged") {
        const int channelId = payload.value("channelId", 0);
        const auto value = payload.find("value");
        if (channelId <= 0 || value == payload.end()) return;
        const std::string valueName = textOf(payload, "valueName");
        const auto flags = payload.find("valueFlags");
        const Json valueFlags = flags != payload.end() && flags->is_array() ? *flags : Json();
        const Model::StateChange change = m_model.applyState(channelId, *value, valueName, valueFlags);
        if (!change.channel || m_model.excluded(*change.device)) return;
        if (change.channel->isEvent()) {
            // An occurrence: said once, never kept.
            if (m_link && m_link->connected()) {
                const std::int64_t ts = payload.value("tsMs", std::int64_t(0));
                m_link->publishEvent(m_topics.channel(change.device->id, change.channel->slug),
                                     eventPayload(*change.channel, *value, valueName, valueFlags, ts));
            }
            return;
        }
        if (!change.channel->hasState()) return;
        Touched t;
        t.devices.insert(change.device->id);
        refresh(t);
        return;
    }
    if (topic == "event.adapter.connectionStateChanged") {
        const auto connected = payload.find("connected");
        if (connected == payload.end() || !connected->is_boolean()) return;
        refresh(m_model.setAdapterConnected(payload.value("adapterId", 0), connected->get<bool>()));
        return;
    }
    if (topic == "event.adapter.added" || topic == "event.adapter.updated") {
        refresh(m_model.upsertAdapter(object("adapter")));
        return;
    }
    if (topic == "event.adapter.removed") {
        refresh(m_model.removeAdapter(object("adapter").value("id", 0)));
        return;
    }
    if (topic == "event.room.updated") {
        refresh(m_model.upsertRoom(object("room")));
        return;
    }
    if (topic == "event.room.removed") {
        refresh(m_model.removeRoom(object("room").value("id", 0)));
        return;
    }
    if (topic == "event.scene.updated") {
        refresh(m_model.upsertScene(object("scene")));
        return;
    }
    if (topic == "event.scene.removed") {
        refresh(m_model.removeScene(payload.value("sceneId", 0)));
        return;
    }
    // event.device.*
    if (const Json adapter = object("adapter"); adapter.is_object()) refresh(m_model.upsertAdapter(adapter));
    const Json device = object("device");
    if (topic == "event.device.removed") {
        refresh(m_model.removeDevice(device.value("id", 0)));
        return;
    }
    const auto channels = payload.find("channels");
    refresh(m_model.upsertDevice(device, channels == payload.end() ? Json() : *channels));
}

// --- publishing ------------------------------------------------------------------

void MqttTransport::send(const std::vector<Message> &messages)
{
    if (m_link) m_link->publish(messages);
}

void MqttTransport::refresh(const Touched &touched, bool force)
{
    for (const int id : touched.devices) {
        const Device *device = m_model.device(id);
        send(m_retained.set("device/" + std::to_string(id),
                            device ? deviceTopics(m_topics, m_model, *device) : TopicMap(), force));
    }
    for (const int id : touched.rooms) {
        const Room *room = m_model.room(id);
        send(m_retained.set("room/" + std::to_string(id), room ? roomTopics(m_topics, m_model, *room) : TopicMap(), force));
    }
    for (const int id : touched.scenes) {
        const Scene *scene = m_model.scene(id);
        send(m_retained.set("scene/" + std::to_string(id), scene ? sceneTopics(m_topics, m_model, *scene) : TopicMap(), force));
    }
    refreshDiscovery(touched);
    if (touched.topology) scheduleBridge();
}

// --- Home Assistant discovery ------------------------------------------------------

void MqttTransport::refreshDiscovery(const Touched &touched)
{
    // Off: nothing is published, and what an earlier run left is the sweep's to clear.
    if (!m_config.discovery.homeAssistant) return;
    for (const int id : touched.devices) {
        const Device *device = m_model.device(id);
        setDiscovery("discovery/" + std::to_string(id),
                     device ? deviceDiscovery(m_discovery, m_model, *device) : TopicMap());
    }
    if (!touched.scenes.empty()) setDiscovery("discovery/scenes", sceneDiscovery(m_discovery, m_model));
}

void MqttTransport::setDiscovery(const std::string &group, TopicMap desired)
{
    // A component that is gone is first said with nothing but its platform, which is what makes
    // Home Assistant remove the entity; the payload without it follows.
    for (const auto &[topic, payload] : desired)
        if (const auto step = removalStep(m_retained.payloadOf(group, topic), payload)) send({Message{topic, *step, true}});
    send(m_retained.set(group, std::move(desired)));
}

void MqttTransport::onHomeAssistantStatus(const phi::runtime::mqtt::Message &message)
{
    // A retained "online" is about the past; what is current went out with the connect.
    if (message.retained || message.payload != "online" || m_discoveryRepublish) return;
    // Home Assistant has just (re)started and only listens now.
    const auto ms = std::chrono::milliseconds(std::uniform_int_distribution<std::int64_t>(0, m_republishWindow.count())(m_random));
    m_discoveryRepublish = runtimeLoop()->timerAfter(ms, [this]() {
        m_discoveryRepublish.reset();
        if (m_running) send(m_retained.messagesOf("discovery/"));
    });
}

// --- the sweep -----------------------------------------------------------------------

void MqttTransport::startSweep()
{
    m_swept = true;
    m_sweep = std::make_unique<Sweep>(runtimeLoop(), [this](int level, const std::string &text) { brokerLog(level, text); });
    // The discovery filter is listened to with Home Assistant mode off as well: a config an earlier run left is cleared.
    m_sweep->start(m_account, {m_topics.base() + "/#", configTopic(m_config.discovery.prefix, "+")}, kSweepWindow,
                   [this](const std::vector<std::string> &topics) {
                       const std::size_t swept = onSweepResult(topics);
                       finishSweepAction({}, swept);
                   });
}

std::size_t MqttTransport::onSweepResult(const std::vector<std::string> &retainedTopics)
{
    if (!m_running) return 0;
    std::vector<Message> clears;
    for (const std::string &topic : retainedTopics) {
        const bool ours = topic.compare(0, m_topics.base().size() + 1, m_topics.base() + "/") == 0
                          || isOwnConfigTopic(m_discovery, topic);
        // bridge/state belongs to the broker link, not to the ledger.
        if (!ours || topic == m_topics.bridgeState() || m_retained.has(topic)) continue;
        clears.push_back(Message{topic, std::string(), true});
    }
    if (clears.empty()) return 0;
    send(clears);
    logInfo("mqtt.sweep", "swept %1 stale topic(s)", {Scalar{static_cast<std::int64_t>(clears.size())}});
    return clears.size();
}

void MqttTransport::scheduleBridge()
{
    if (m_bridgeTimer || !m_running) return;
    m_bridgeTimer = runtimeLoop()->timerAfter(kBridgeDebounce, [this]() {
        m_bridgeTimer.reset();
        refreshBridge();
    });
}

void MqttTransport::refreshBridge()
{
    m_bridgeTimer.reset();
    BridgeInfo info;
    info.version = PHI_MQTT_VERSION;
    info.sdk = kTransportApiVersion;
    info.instance = m_instance;
    info.tenant = m_tenant;
    send(m_retained.set("bridge", bridgeTopics(m_topics, m_model, info)));
}

// The consumer's picture of a device is put back to what the house says, even
// where the retained topics already say it: whoever commanded it has not seen
// the answer.
void MqttTransport::republishDevice(int deviceId)
{
    Touched t;
    t.devices.insert(deviceId);
    refresh(t, true);
}

// --- management --------------------------------------------------------------------

JsonText MqttTransport::describeManagement() const
{
    ManagementState state;
    state.running = m_running;
    state.foreignBroker = m_config.broker.has_value();
    state.homeAssistant = m_config.discovery.homeAssistant;
    state.readOnly = m_config.readOnly;
    if (m_link) {
        state.hasLink = true;
        state.connected = m_link->connected();
        state.host = m_account.host;
        state.port = m_account.port;
        state.username = m_account.username;
        state.lastError = m_link->lastError();
    }
    for (const auto &[id, device] : m_model.devices())
        if (!m_model.excluded(device)) ++state.devices;
    state.topics = m_retained.topicCount();

    // Members for the inside of a descriptor: the dump of an object without its braces.
    const auto members = [](const Json &object) {
        const std::string text = object.dump();
        return text.substr(1, text.size() - 2);
    };
    const std::string republish = makeActionDescriptor(
        "republish", "Republish everything", "Says every retained topic again, and the Home Assistant discovery.");
    const std::string sweep = makeActionDescriptor(
        "sweep", "Sweep my topics", "Looks at what the broker still holds and clears the topics that are no longer ours to publish.",
        members(Json{{"confirm",
                      {{"title", "Sweep my topics?"},
                       {"message", "Clears the retained topics under " + m_config.baseTopic
                                       + "/ and this box's Home Assistant discovery that the transport no longer publishes. What is current stays."},
                       {"okLabel", "Sweep"}}}}));
    const std::string settings = makeActionDescriptor(
        "settings", "Settings",
        "Home Assistant discovery, read-only, the base topic and a broker of your own. Saving restarts the transport.",
        members(Json{{"hasForm", true}, {"form", settingsForm(m_config)}}));
    return makeManagementDescription(managementSummary(state), {republish, sweep, settings});
}

void MqttTransport::failAction(CmdId cmdId, const std::string &message, int statusCode) const
{
    if (cmdId != 0) completeAction(cmdId, makeActionResultError(message, statusCode));
}

bool MqttTransport::invokeAction(CmdId cmdId, std::string_view actionId, std::string_view paramsJson)
{
    if (actionId != "republish" && actionId != "sweep" && actionId != "settings") return false;
    if (!m_running) {
        failAction(cmdId, "The transport is not running", status::kFailure);
        return true;
    }
    if (actionId == "republish") republishAction(cmdId);
    else if (actionId == "sweep") sweepAction(cmdId);
    else settingsAction(cmdId, paramsJson);
    return true;
}

void MqttTransport::republishAction(CmdId cmdId)
{
    if (!m_link || !m_link->connected()) {
        failAction(cmdId, "The broker is not connected", status::kFailure);
        return;
    }
    // What a reconnect does: the ledger says it all again, discovery included, and the clears that waited.
    const std::vector<Message> messages = m_retained.replayAll();
    send(messages);
    logInfo("mqtt.republish", "republished %1 topic(s)", {Scalar{static_cast<std::int64_t>(messages.size())}});
    completeAction(cmdId, makeActionResultText(std::to_string(messages.size()) + (messages.size() == 1 ? " topic republished" : " topics republished")));
}

void MqttTransport::sweepAction(CmdId cmdId)
{
    if (!m_link || !m_link->connected()) {
        failAction(cmdId, "The broker is not connected", status::kFailure);
        return;
    }
    if (m_sweepActionId != 0 || (m_sweep && m_sweep->running())) {
        failAction(cmdId, "A sweep is already running", status::kBusy);
        return;
    }
    m_sweepActionId = cmdId;
    m_sweepActionTimeout = runtimeLoop()->timerAfter(kSweepActionTimeout, [this]() {
        finishSweepAction("The broker did not answer the sweep", 0);
    });
    startSweep();
}

void MqttTransport::finishSweepAction(const std::string &error, std::size_t swept)
{
    if (m_sweepActionId == 0) return;
    const CmdId cmdId = m_sweepActionId;
    m_sweepActionId = 0;
    m_sweepActionTimeout.reset();
    if (!error.empty()) failAction(cmdId, error, status::kFailure);
    else completeAction(cmdId, makeActionResultText(std::to_string(swept) + " stale topic(s) swept"));
}

void MqttTransport::settingsAction(CmdId cmdId, std::string_view paramsJson)
{
    const Json params = Json::parse(paramsJson, nullptr, false);
    if (!params.is_object()) {
        failAction(cmdId, "The settings are not a form", status::kInvalidArgument);
        return;
    }
    // The override is read again for every save: another editor (phi-cli) may have written it since the card was drawn.
    const AsyncResult r = callCoreAsync(kTopicConfigGet, dumpJson(Json{{"pluginType", kPluginType}}), mqttIdentity());
    if (!r.accepted) {
        failAction(cmdId, "Core refused to read the config: " + (r.error ? r.error->message : std::string("no reason")), status::kFailure);
        return;
    }
    Pending pending{PendingKind::ConfigGet};
    pending.action = cmdId;
    pending.params = std::string(paramsJson);
    m_pending[r.cmdId] = std::move(pending);
}

void MqttTransport::onConfigRead(const Pending &pending, const Json &payload)
{
    if (payload.value("status", 0) != 0) {
        const std::string detail = errorTextOf(payload);
        failAction(pending.action, "Core refused to read the config" + (detail.empty() ? std::string() : ": " + detail), status::kFailure);
        return;
    }
    const auto object = [&](const char *key) {
        const auto it = payload.find(key);
        return it != payload.end() && it->is_object() ? *it : Json::object();
    };
    Json merged;
    std::string error;
    if (!mergeSettings(object("override"), object("effective"), Json::parse(pending.params, nullptr, false), &merged, &error)) {
        failAction(pending.action, error, status::kInvalidArgument);
        return;
    }
    // core replaces the whole override, so the whole object goes back; restart is what applies it.
    const AsyncResult r = callCoreAsync(
        kTopicConfigSet, dumpJson(Json{{"pluginType", kPluginType}, {"override", merged}, {"restart", true}}), mqttIdentity());
    if (!r.accepted) {
        failAction(pending.action, "Core refused to save the settings: " + (r.error ? r.error->message : std::string("no reason")), status::kFailure);
        return;
    }
    Pending next{PendingKind::ConfigSet};
    next.action = pending.action;
    m_pending[r.cmdId] = std::move(next);
}

void MqttTransport::settleActions()
{
    for (const auto &[id, pending] : m_pending) {
        if (pending.action == 0) continue;
        if (pending.kind == PendingKind::ConfigSet) completeAction(pending.action, makeActionResultText("Saved; the transport restarts."));
        else failAction(pending.action, "The transport stopped before core answered", status::kFailure);
    }
    finishSweepAction("The transport stopped during the sweep", 0);
}

// --- commands from the broker -----------------------------------------------------

void MqttTransport::onBrokerMessage(const phi::runtime::mqtt::Message &message)
{
    if (!m_running) return;
    if (m_config.discovery.homeAssistant && message.topic == statusTopic(m_config.discovery.prefix)) {
        onHomeAssistantStatus(message);
        return;
    }
    if (m_config.readOnly) return;
    const Topics::Command cmd = m_topics.parseCommand(message.topic);
    if (cmd.kind == Topics::Command::Kind::None) return;
    // A command is an act, not a state. A retained one is replayed at every
    // subscribe and would switch the device again each time (Tasmota's "ghost
    // switching").
    if (message.retained) {
        logWarn("mqtt.command", "Ignored a retained command on %1", {Scalar{message.topic}});
        return;
    }
    try {
        if (cmd.kind == Topics::Command::Kind::SceneSet) {
            if (!m_model.scene(cmd.id)) {
                logWarn("mqtt.command", "Scene %1 is not known", {Scalar{static_cast<std::int64_t>(cmd.id)}});
                return;
            }
            if (!parseSceneSet(message.payload)) {
                logWarn("mqtt.command", "A scene is set with ON; %1 said %2", {Scalar{message.topic}, Scalar{message.payload}});
                return;
            }
            invokeScene(cmd.id);
            return;
        }
        const Device *device = m_model.device(cmd.id);
        if (!device || m_model.excluded(*device)) {
            logWarn("mqtt.command", "Device %1 is not known", {Scalar{static_cast<std::int64_t>(cmd.id)}});
            return;
        }
        if (cmd.kind == Topics::Command::Kind::ChannelSet) {
            const Channel *channel = device->bySlug(cmd.slug);
            if (!channel) {
                logWarn("mqtt.command", "Device %1 has no channel %2", {Scalar{static_cast<std::int64_t>(cmd.id)}, Scalar{cmd.slug}});
                return;
            }
            if (!channel->writable()) {
                logWarn("mqtt.command", "Channel %1 of device %2 is read-only", {Scalar{cmd.slug}, Scalar{static_cast<std::int64_t>(cmd.id)}});
                return;
            }
            const ParsedValue parsed = parseChannelPayload(*channel, message.payload);
            if (!parsed.ok) {
                logWarn("mqtt.command", "Not a value for channel %1 of device %2: %3",
                        {Scalar{cmd.slug}, Scalar{static_cast<std::int64_t>(cmd.id)}, Scalar{parsed.error}});
                return;
            }
            invokeChannel(device->id, channel->id, parsed.value);
            return;
        }
        // device/<id>/set: one invoke per key.
        std::vector<std::pair<std::string, Json>> items;
        std::string error;
        if (!parseDeviceSet(message.payload, &items, &error)) {
            logWarn("mqtt.command", "%1: %2", {Scalar{message.topic}, Scalar{error}});
            return;
        }
        for (const auto &[key, value] : items) {
            // The device JSON's own keys: a consumer may write back what it read.
            if (key == "name" || key == "room" || key == "roomId" || key == "class") continue;
            const Channel *channel = device->bySlug(key);
            if (!channel || !channel->writable()) {
                logWarn("mqtt.command", "Device %1 has no writable channel %2", {Scalar{static_cast<std::int64_t>(cmd.id)}, Scalar{key}});
                continue;
            }
            const ParsedValue parsed = parseChannelJson(*channel, value);
            if (!parsed.ok) {
                logWarn("mqtt.command", "Not a value for channel %1 of device %2: %3",
                        {Scalar{key}, Scalar{static_cast<std::int64_t>(cmd.id)}, Scalar{parsed.error}});
                continue;
            }
            invokeChannel(device->id, channel->id, parsed.value);
        }
    } catch (const Json::exception &e) {
        logWarn("mqtt.command", "A command on %1 was dropped: %2", {Scalar{message.topic}, Scalar{std::string(e.what())}});
    }
}

void MqttTransport::invokeChannel(int deviceId, int channelId, const Json &value)
{
    const Json payload{{"channelId", channelId}, {"value", value}};
    logInfo("mqtt.invoke", "MQTT sets channel %1 = %2", {Scalar{static_cast<std::int64_t>(channelId)}, Scalar{dumpJson(value)}});
    const AsyncResult r = callCoreAsync(kTopicChannelInvoke, dumpJson(payload), mqttIdentity());
    if (!r.accepted) {
        logWarn("mqtt.invoke", "cmd.channel.invoke for channel %1 refused: %2",
                {Scalar{static_cast<std::int64_t>(channelId)}, Scalar{r.error ? r.error->message : std::string("no reason")}});
        republishDevice(deviceId);
        return;
    }
    Pending pending{PendingKind::ChannelInvoke};
    pending.deviceId = deviceId;
    pending.channelId = channelId;
    m_pending[r.cmdId] = pending;
}

void MqttTransport::invokeScene(int sceneId)
{
    const AsyncResult r = callCoreAsync(kTopicSceneInvoke, dumpJson(Json{{"sceneId", sceneId}}), mqttIdentity());
    if (!r.accepted) {
        logWarn("mqtt.invoke", "cmd.scene.invoke for scene %1 refused: %2",
                {Scalar{static_cast<std::int64_t>(sceneId)}, Scalar{r.error ? r.error->message : std::string("no reason")}});
        return;
    }
    Pending pending{PendingKind::SceneInvoke};
    pending.sceneId = sceneId;
    m_pending[r.cmdId] = pending;
}

void MqttTransport::onInvokeResult(const Pending &pending, const Json &payload)
{
    const int status = payload.value("status", 0);
    if (status == 0) return;
    const std::string reason = [&]() {
        std::string text = textOf(payload, "statusName");
        const std::string detail = errorTextOf(payload);
        if (text.empty()) text = "failed";
        return detail.empty() ? text : text + " (" + detail + ")";
    }();
    if (pending.kind == PendingKind::SceneInvoke) {
        logWarn("mqtt.invoke", "Scene %1 was not set: %2", {Scalar{static_cast<std::int64_t>(pending.sceneId)}, Scalar{reason}});
        return;
    }
    logWarn("mqtt.invoke", "Channel %1 refused a command from MQTT: %2",
            {Scalar{static_cast<std::int64_t>(pending.channelId)}, Scalar{reason}});
    // The consumer sees the truth again: the value core names if it names
    // one, else the last one this transport knows.
    if (const auto rb = payload.find("rollbackValue"); rb != payload.end() && !rb->is_null())
        m_model.applyRollback(pending.channelId, *rb);
    republishDevice(pending.deviceId);
}

} // namespace phi::endpoint
