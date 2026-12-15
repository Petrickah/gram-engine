#include "Gram/Scripting/Common.hpp"
#include "Gram/Scripting/GameAPI.hpp"
#include "Gram/Scripting/HostAPI.hpp"

GRAM_NAMESPACE_BEGIN

// The name of the system Run is running, so HostAPI::Log (which gets no host pointer) can log
// through that system's logger. nullptr between systems. Only the main thread runs systems.
static const char* s_RunningSystem = nullptr;

GameAPILoader::~GameAPILoader()
{
    if (m_Game)
    {
        m_Game->OnUnload();
        m_Game = nullptr;
    }
    
    m_Systems.clear();
    m_GameLibrary.reset();

    std::error_code error;
    std::filesystem::remove_all(m_Workspace / "hot", error);
    GramCheckVoid(!error, "{}: couldn't remove the hot directory: {}", m_Name, error.message());
}

GameAPILoader::GameAPILoader(World& world, const std::filesystem::path& workspace, const std::string& libraryName)
    : m_World(world)
    , m_Name(libraryName)
    , m_Workspace(workspace)
    , m_LastFrame(std::chrono::steady_clock::now())
    , m_Host(Gram::HostAPI {
        .Host = this,
        .Log  = [](Gram::LogLevel level, const char* message)
        {
#ifdef GRAM_LOGGER_ENABLED
            // Inside a system, its own logger ("System.tick"); outside (on_load, the panic hook
            // before any system ran), the editor's.
            spdlog::logger* logger = s_RunningSystem ? GetSystemLogger(s_RunningSystem) : GetEditorLogger();
            if (!logger) return;

            switch (level)
            {
            case Gram::LogLevel::Trace:   logger->log(spdlog::level::trace, message); break;
            case Gram::LogLevel::Info:    logger->log(spdlog::level::info,  message); break;
            case Gram::LogLevel::Warning: logger->log(spdlog::level::warn,  message); break;
            case Gram::LogLevel::Error:   logger->log(spdlog::level::err,   message); break;
            default:                      logger->error("Unknown logging level for: {}", message); break;
            }
#else
            (void)level; (void)message;
#endif // #ifdef GRAM_LOGGER_ENABLED
        },
        .RegisterSystem = [](void* host, const System::Descriptor* desc)
        {
            Gram::GameAPILoader* loader = static_cast<Gram::GameAPILoader*>(host);
            GramCheckVoid(loader && desc, "RegisterSystem: invalid arguments, the loader and system descriptor were nullptr");

            System::Descriptor copy = *desc;           // borrow the descriptor from Rust over to C++ via copy
            copy.Name [sizeof(copy.Name)  - 1] = '\0'; // setup de null terminator, we can't trust Rust is giving it
            copy.Event[sizeof(copy.Event) - 1] = '\0'; // setup de null terminator, we can't trust Rust is giving it
            loader->m_Systems.push_back(RegisteredSystem { .Descriptor = copy, .Enabled = !loader->m_DisabledSystems.contains(copy.Name) });
        },
        .GetComponent = [](void* host, ObjectID entity, ComponentID component) -> void*
        {
            auto* loader = static_cast<Gram::GameAPILoader*>(host);
            return loader ? loader->m_World.GetComponent(entity, component) : nullptr;
        },
        .GetComponentCount = [](void* host, ComponentID component) -> uint32_t
        {
            auto* loader = static_cast<Gram::GameAPILoader*>(host);
            return loader ? loader->m_World.ComponentCount(component) : 0;
        },
        .GetComponentAt = [](void* host, ComponentID component, uint32_t position, ObjectID* entity) -> void*
        {
            auto* loader = static_cast<Gram::GameAPILoader*>(host);
            return loader ? loader->m_World.ComponentAt(component, position, entity) : nullptr;
        }
    })
{
    std::error_code error;
    std::filesystem::remove_all(m_Workspace / "hot", error);
    GramCheckVoid(!error, "{}: couldn't remove the hot directory: {}", m_Name, error.message());

    Reload();
}

const GameAPILoader::GameAPI* GameAPILoader::FindGameAPI()
{
    GameAPILoader::GetGameAPIFunction getGameAPIFunc = m_GameLibrary->FindSymbol<GameAPILoader::GetGameAPIFunction>("game_get_api");
    GramCheckNull(getGameAPIFunc, "no valid game api: game_get_api not found");
    if (const GameAPI* gameLogic = getGameAPIFunc())
    {
        GramCheckNull(gameLogic->Version == GameAPILoader::GameAPIVersion, "no valid game api: wrong version");
        return gameLogic->OnLoad(&m_Host);
    }

    return nullptr;
}

bool GameAPILoader::OnDrawFrame()
{
    if (m_ReplayState == ReplayState::Building) FinishBuild();   // first: EnterPlaying resets m_LastFrame

    const auto now = std::chrono::steady_clock::now();
    const float deltaTime = m_FixedTimeStep.value_or(std::chrono::duration<float>(now - m_LastFrame).count());
    m_LastFrame = now;
    auto events = std::exchange(m_PendingEvents, {});

    // A rebuild pressed while playing (Building, coming from Playing) keeps the game running until the new
    // library is there.
    const bool running = m_ReplayState == ReplayState::Playing
                      || (m_ReplayState == ReplayState::Building && m_PreviousReplayState == ReplayState::Playing);
    if (m_Game && running)
    {
        m_PlayTime += deltaTime;

        System::Context ctx
        {
            .DeltaTime = deltaTime,
            .Time = m_PlayTime,
            .EventTarget = InvalidObjectID,
        };

        for (RegisteredSystem& system : m_Systems)
        {
            if (system.Descriptor.Stage != System::Stage::Update) continue;

            Run(system, ctx);
        }

        for (const PendingEvent& event : events)
        {
            for (RegisteredSystem& system : m_Systems)
            {
                if (system.Descriptor.Stage != System::Stage::Event || event.Name != system.Descriptor.Event) continue;

                ctx.EventTarget = event.Target;
                Run(system, ctx);
            }
        }
    }

    if (now - m_LastCheck < std::chrono::milliseconds(500)) return true;
    m_LastCheck = now;

    std::error_code error;
    const auto writeTime = std::filesystem::last_write_time(m_Workspace / Gram::GetDynamicLibraryFileName(m_Name), error);
    if (!error && writeTime != m_LoadedWriteTime) Reload();

    return true;
}

void GameAPILoader::Play()
{
    // From Playing too: a rebuild and reload without stopping (a failed build goes back to Playing).
    if (m_ReplayState == ReplayState::Building) return;
    m_PreviousReplayState = m_ReplayState;

    std::optional<ProcessCommand> command = ReadProcessCommand(m_Workspace / (m_Name + ".gram-build"));
    if (!command)
    {
        // Not built by gram (a copied game folder): play what's loaded.
        GramWarning("{}: no build command next to the executable, playing what's loaded", m_Name);
        EnterPlaying();
        return;
    }

    // Taken on the main thread: the thread only logs through it, and its sinks are thread-safe (_mt).
    spdlog::logger* logger = GetEditorLogger();
    m_Build = std::async(std::launch::async, [command = std::move(*command), logger]
        {
            return RunProcess(command, [logger](std::string_view line) { if (logger) logger->info("{}", line); });
        });
    m_ReplayState = ReplayState::Building;
}

void GameAPILoader::FinishBuild()
{
    if (m_Build.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;

    const int exitCode = m_Build.get();
    if (exitCode != 0)
    {
        GramError("{}: the build failed (exit code {}), see the log above", m_Name, exitCode);
        m_ReplayState = m_PreviousReplayState;
        return;
    }

    std::error_code error;
    const auto writeTime = std::filesystem::last_write_time(m_Workspace / GetDynamicLibraryFileName(m_Name), error);
    if (!error && writeTime != m_LoadedWriteTime) Reload();
    EnterPlaying();
}

void GameAPILoader::EnterPlaying()
{
    if (m_PreviousReplayState == ReplayState::Stopped)
    {
        m_Snapshot = m_World.TakeSnapshot();
        m_PlayTime = 0.0;
    }
    m_LastFrame = std::chrono::steady_clock::now();   // the time spent building isn't a frame
    m_ReplayState = ReplayState::Playing;
}

void GameAPILoader::Pause()
{
    if (m_ReplayState == ReplayState::Playing) m_ReplayState = ReplayState::Paused;
}

void GameAPILoader::Stop()
{
    if (m_ReplayState != ReplayState::Playing && m_ReplayState != ReplayState::Paused) return;

    if (m_Snapshot) m_World.RestoreSnapshot(*m_Snapshot);
    m_Snapshot.reset();
    m_PendingEvents.clear();
    m_ReplayState = ReplayState::Stopped;
}

void GameAPILoader::OnWorldReplaced()
{
    if (m_Snapshot) m_Snapshot = m_World.TakeSnapshot();
    m_PendingEvents.clear();
}

void GameAPILoader::Run(RegisteredSystem& system, System::Context& ctx)
{
    if (!system.Enabled) return;

    const auto start = std::chrono::steady_clock::now();
    s_RunningSystem = system.Descriptor.Name;
    m_Game->RunSystem(system.Descriptor.Index, &ctx);
    s_RunningSystem = nullptr;
    system.LastRunMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void GameAPILoader::SetSystemEnabled(std::string_view name, bool enabled)
{
    if (enabled) m_DisabledSystems.erase(std::string(name));
    else         m_DisabledSystems.emplace(name);

    for (RegisteredSystem& system : m_Systems)
        if (name == system.Descriptor.Name) system.Enabled = enabled;
}

void GameAPILoader::Reload()
{
    if (m_Game)
    {
        m_Game->OnUnload();
        m_Game = nullptr;
    }
    
    CopyOnLoad();
}

void GameAPILoader::Emit(std::string_view name, ObjectID target)
{
    m_PendingEvents.push_back(PendingEvent { .Name = std::string(name), .Target = target });
}

void GameAPILoader::CopyOnLoad()
{
    m_Systems.clear();

    const std::filesystem::path original = m_Workspace / Gram::GetDynamicLibraryFileName(m_Name);
    const std::filesystem::path hotDir   = m_Workspace / "hot";

    std::error_code error;
    if (!m_LoadedCopy.empty()) std::filesystem::remove(m_LoadedCopy, error);
    std::filesystem::create_directories(hotDir, error);

    m_LoadedWriteTime = std::filesystem::last_write_time(original, error);

    // libGameLogic.dylib → hot/libGameLogic_3.dylib
    const std::filesystem::path copy = hotDir / std::format("{}_{}{}",
        original.stem().string(), ++m_LoadCount, original.extension().string());

    std::filesystem::copy_file(original, copy, std::filesystem::copy_options::overwrite_existing, error);

    GramCheckVoid(!error, "{}: couldn't copy {} to {}: {}", m_Name, original.string(), copy.string(), error.message());

    m_LoadedCopy  = copy;
    m_GameLibrary.reset();
    m_GameLibrary = std::make_unique<Gram::DynamicLibrary>(copy);
    GramCheckVoid(m_GameLibrary->IsValid(), "{}: error loading the game logic library", m_Name);
    
    m_Game = FindGameAPI();

    // Clear the systems after a failed attempt to reload
    if (!m_Game && !m_Systems.empty()) m_Systems.clear();
}

GRAM_NAMESPACE_END
