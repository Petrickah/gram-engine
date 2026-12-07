#pragma once

GRAM_NAMESPACE_BEGIN

class Application
{
public:
    Application() = default;
    virtual ~Application() = default;
    virtual bool Run() = 0;

    // Asked for while running (the editor's Scene combo): Run ends as if the window were closed, and the entry point
    // destroys this application and makes a new one through CreateApplication, in the same process (a debugger stays
    // attached). The game decides what the new one loads; the logger and its messages carry over.
    virtual void RequestRestart() { m_RestartRequested = true; }
    bool IsRestartRequested() const { return m_RestartRequested; }

private:
    bool m_RestartRequested = false;
};

GRAM_NAMESPACE_END
