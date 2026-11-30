// Copyright 2023 Kushview, LLC <info@kushview.net>
// SPDX-License-Identifier: GPL-3.0-or-later

#include <element/juce/osc.hpp>

#include <optional>

#include <element/context.hpp>
#include <element/devices.hpp>
#include <element/processor.hpp>
#include <element/session.hpp>
#include <element/settings.hpp>
#include <element/ui.hpp>
#include <element/ui/commands.hpp>

#include "services/oscservice.hpp"
#include "services/sessionservice.hpp"

#define ELEMENT_OSC_ADDRESS_COMMAND "/element/command"
#define ELEMENT_OSC_ADDRESS_ENGINE "/element/engine"
#define ELEMENT_OSC_ADDRESS_GRAPH "/element/graph"
#define ELEMENT_OSC_ADDRESS_QUERY "/element/query"
#define ELEMENT_OSC_ADDRESS_RELOAD "/element/reload"
#define ELEMENT_OSC_ADDRESS_STATE "/element/state"

using namespace juce;

namespace element {

struct CommandOSCListener final : juce::OSCReceiver::ListenerWithOSCAddress<>
{
    CommandOSCListener (Context& w)
        : world (w)
    {
    }

    void oscMessageReceived (const juce::OSCMessage& message) override
    {
        const auto msg = message[0];
        if (! msg.isString())
            return;

        const auto command = Commands::fromString (msg.getString());
        if (command != Commands::invalid)
        {
            // noop
        }
    }

private:
    [[maybe_unused]] Context& world;
};

//=============================================================================
struct EngineOSCListener final : OSCReceiver::ListenerWithOSCAddress<>
{
    EngineOSCListener (Context& g)
        : globals (g)
    {
    }

    void oscMessageReceived (const juce::OSCMessage& message) override
    {
        const auto slug = message[0];
        if (! slug.isString())
            return;

        if (message.size() >= 2 && slug.getString().toLowerCase().trim() == "samplerate")
            handleSampleRate (message[1]);
    }

private:
    Context& globals;

    void handleSampleRate (const OSCArgument& arg)
    {
        double sampleRate = 0.0;
        switch (arg.getType())
        {
            // see juce_OSCTypes.cpp for other types
            case 'i':
                sampleRate = (double) arg.getInt32();
                break;
            case 'f':
                sampleRate = (double) roundToInt (arg.getFloat32());
                break;
            default:
                break;
        }

        if (sampleRate <= 0.0)
            return;

        auto& devs = globals.devices();
        auto setup = devs.getAudioDeviceSetup();
        if (sampleRate != setup.sampleRate)
        {
            setup.sampleRate = sampleRate;
            devs.setAudioDeviceSetup (setup, true);
        }
    }
};

//=============================================================================
/** Reads an OSC int32 or float32 argument as an int, rounding floats.

    @return the value, or nothing for any other argument type
*/
static std::optional<int> getIntArgument (const OSCArgument& arg)
{
    if (arg.isInt32())
        return arg.getInt32();
    if (arg.isFloat32())
        return roundToInt (arg.getFloat32());
    return std::nullopt;
}

/** Handles `/element/graph <index>`: switches the active session graph. */
struct GraphOSCListener final : OSCReceiver::ListenerWithOSCAddress<>
{
    GraphOSCListener (Context& g)
        : globals (g)
    {
    }

    void oscMessageReceived (const juce::OSCMessage& message) override
    {
        if (message.isEmpty())
            return;

        const auto parsed = getIntArgument (message[0]);
        if (! parsed)
            return;
        const int index = *parsed;

        // OSC arrives on a network thread; graph changes must run on the message thread.
        MessageManager::callAsync ([this, index]() {
            if (auto* gui = globals.services().find<GuiService>())
                gui->activateGraph (index);
        });
    }

private:
    Context& globals;
};

//=============================================================================
/** Handles `/element/query <replyPort>`.

    Replies to 127.0.0.1:replyPort with
    `/element/state <activeGraph:int> <numGraphs:int> <sessionFile:string>
    <sampleRate:float> <bufferSize:int> <deviceName:string>`.
    The session file is empty for an unsaved session. Without a session or an
    open audio device the matching fields are -1/0/empty.

    Listeners of the default type run on the message thread (see
    OSCReceiver::MessageLoopCallback), so the model and device manager are read directly.
*/
struct QueryOSCListener final : OSCReceiver::ListenerWithOSCAddress<>
{
    QueryOSCListener (Context& g, OSCSender& s)
        : globals (g),
          sender (s)
    {
    }

    void oscMessageReceived (const juce::OSCMessage& message) override
    {
        const auto port = message.isEmpty() ? std::nullopt : getIntArgument (message[0]);
        if (! port || *port < 1 || *port > 65535)
            return;

        int activeGraph = -1;
        int numGraphs = 0;
        if (auto session = globals.session())
        {
            activeGraph = session->getActiveGraphIndex();
            numGraphs = session->getNumGraphs();
        }

        String sessionFile;
        if (auto* sessions = globals.services().find<SessionService>())
            sessionFile = sessions->getSessionFile().getFullPathName();

        float sampleRate = 0.f;
        int bufferSize = 0;
        String deviceName;
        if (auto* device = globals.devices().getCurrentAudioDevice())
        {
            sampleRate = (float) device->getCurrentSampleRate();
            bufferSize = device->getCurrentBufferSizeSamples();
            deviceName = device->getName();
        }

        sender.sendToIPAddress ("127.0.0.1",
                                *port,
                                OSCMessage (ELEMENT_OSC_ADDRESS_STATE,
                                            activeGraph,
                                            numGraphs,
                                            sessionFile,
                                            sampleRate,
                                            bufferSize,
                                            deviceName));
    }

private:
    Context& globals;
    OSCSender& sender;
};

//=============================================================================
/** Handles `/element/reload <graphIndex> <nodeName>`.

    Feeds each hosted plugin named nodeName in that graph its own state again,
    so a plugin that reads a file when its state is set (e.g. a convolver IR)
    picks up a file that was overwritten on disk. Unknown graphs and names are
    ignored. Runs on the message thread like Node::restoreOwnPluginState().
*/
struct ReloadOSCListener final : OSCReceiver::ListenerWithOSCAddress<>
{
    ReloadOSCListener (Context& g)
        : globals (g)
    {
    }

    void oscMessageReceived (const juce::OSCMessage& message) override
    {
        if (message.size() < 2 || ! message[1].isString())
            return;

        const auto index = getIntArgument (message[0]);
        auto session = globals.session();
        if (! index || session == nullptr || ! isPositiveAndBelow (*index, session->getNumGraphs()))
            return;

        const auto name = message[1].getString();
        const auto graph = session->getGraph (*index);
        for (int i = 0; i < graph.getNumNodes(); ++i)
        {
            const auto node = graph.getNode (i);
            if (node.getName() != name)
                continue;

            ProcessorPtr object = node.getObject();
            if (auto* plugin = object != nullptr ? object->getAudioProcessor() : nullptr)
            {
                MemoryBlock state;
                plugin->getStateInformation (state);
                if (state.getSize() > 0)
                    plugin->setStateInformation (state.getData(), (int) state.getSize());
            }
        }
    }

private:
    Context& globals;
};

//=============================================================================
class OSCService::Impl
{
public:
    Impl (OSCService& o)
        : owner (o) {}
    ~Impl() {}

    bool startServer()
    {
        if (isServing())
            return true;
        serving = receiver.connect (serverPort);
        return serving;
    }

    bool stopServer()
    {
        if (! isServing())
            return true;
        const auto result = receiver.disconnect();
        if (result)
            serving = false;
        return result;
    }

    bool isServing() const { return serving; }

    void setServerPort (int newPort)
    {
        if (newPort == serverPort)
            return;
        const auto wasServing = isServing();
        stopServer();
        serverPort = newPort;
        if (wasServing)
            startServer();
    }

    void initialize()
    {
        if (listenersReady == true)
            return;

        application.reset (new CommandOSCListener (owner.context()));
        receiver.addListener (application.get(), ELEMENT_OSC_ADDRESS_COMMAND);

        engine.reset (new EngineOSCListener (owner.context()));
        receiver.addListener (engine.get(), ELEMENT_OSC_ADDRESS_ENGINE);

        graph.reset (new GraphOSCListener (owner.context()));
        receiver.addListener (graph.get(), ELEMENT_OSC_ADDRESS_GRAPH);

        // Unbound socket the query replies leave from, see QueryOSCListener.
        sender.connect ("127.0.0.1", 0);
        query.reset (new QueryOSCListener (owner.context(), sender));
        receiver.addListener (query.get(), ELEMENT_OSC_ADDRESS_QUERY);

        reload.reset (new ReloadOSCListener (owner.context()));
        receiver.addListener (reload.get(), ELEMENT_OSC_ADDRESS_RELOAD);

        listenersReady = true;
    }

    void shutdown()
    {
        if (! listenersReady)
            return;
        listenersReady = false;

        receiver.removeListener (application.get());
        receiver.removeListener (engine.get());
        receiver.removeListener (graph.get());
        receiver.removeListener (query.get());
        receiver.removeListener (reload.get());

        application.reset();
        engine.reset();
        graph.reset();
        query.reset();
        reload.reset();
        sender.disconnect();
    }

    int getHostPort() const { return serverPort; }

private:
    OSCService& owner;
    OSCSender sender;
    OSCReceiver receiver { "elosc" };

    bool listenersReady = false;
    bool serving { false };
    int serverPort { 9000 };

    std::unique_ptr<CommandOSCListener> application;
    std::unique_ptr<EngineOSCListener> engine;
    std::unique_ptr<GraphOSCListener> graph;
    std::unique_ptr<QueryOSCListener> query;
    std::unique_ptr<ReloadOSCListener> reload;
};

//=============================================================================

OSCService::OSCService()
{
    impl.reset (new Impl (*this));
}

OSCService::~OSCService()
{
    impl.reset();
}

void OSCService::refreshWithSettings (bool alertOnFail)
{
    auto& settings = context().settings();
    impl->stopServer();
    impl->setServerPort (settings.getOscHostPort());

    if (settings.isOscHostEnabled())
    {
        if (! impl->startServer() && alertOnFail)
        {
            String msg = "Could not start OSC host on port ";
            msg << impl->getHostPort();
            AlertWindow::showMessageBoxAsync (AlertWindow::WarningIcon,
                                              "OSC Host",
                                              msg);
        }
    }
}

void OSCService::activate()
{
    impl->initialize();
    refreshWithSettings (false);
}

void OSCService::deactivate()
{
    impl->stopServer();
    impl->shutdown();
}

} // namespace element
