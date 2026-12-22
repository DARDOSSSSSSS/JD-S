#include <juce_audio_processors/juce_audio_processors.h>
using namespace juce;

static File dataDir()
{
    auto d = File::getSpecialLocation(File::userApplicationDataDirectory).getChildFile("AIMixingAssistant");
    d.createDirectory();
    return d;
}
static File databaseFile() { return dataDir().getChildFile("plugins.xml"); }

// Child process: loads one plugin file, so a crashing plugin cannot take down the app.
static int runWorker(const String& pluginPath, const File& output)
{
    VST3PluginFormat format;
    OwnedArray<PluginDescription> found;
    format.findAllTypesForFile(found, pluginPath);

    XmlElement root("PLUGINS");
    for (auto* d : found)
        root.addChildElement(d->createXml().release());
    return root.writeTo(output) ? 0 : 1;
}

class Scanner : public Thread
{
public:
    Scanner() : Thread("scanner") {}
    ~Scanner() override { stopThread(5000); }

    void begin()
    {
        if (isThreadRunning()) return;
        VST3PluginFormat format;
        files = format.searchPathsForPlugins(format.getDefaultLocationsToSearch(), true, false);
        setMessage("Found " + String(files.size()) + " VST3 files");
        startThread();
    }

    String getMessage() const { const ScopedLock sl(lock); return message; }

private:
    void setMessage(const String& m) { const ScopedLock sl(lock); message = m; }

    void run() override
    {
        XmlElement db("DATABASE");
        const auto exe = File::getSpecialLocation(File::currentExecutableFile).getFullPathName();
        int failures = 0;

        for (int i = 0; i < files.size(); ++i)
        {
            const auto path = files[i];
            setMessage("Scanning " + String(i + 1) + "/" + String(files.size()) + ": " + path);
            const auto out = File::createTempFile(".xml");
            ChildProcess process;
            String status = "failed";
            std::unique_ptr<XmlElement> result;

            if (process.start(StringArray { exe, "--scan", path, out.getFullPathName() }, 0))
            {
                const auto start = Time::getMillisecondCounter();
                while (process.isRunning() && ! threadShouldExit()
                       && Time::getMillisecondCounter() - start < 60000)
                    wait(50);

                const bool stillRunning = process.isRunning();
                if (stillRunning) process.kill();
                if (threadShouldExit()) { out.deleteFile(); setMessage("Scan cancelled; previous library kept"); return; }

                if (stillRunning) status = "timed out";
                else result = parseXML(out);
            }
            out.deleteFile();

            if (result != nullptr)
                status = result->getNumChildElements() > 0 ? "ok" : "no plugins found";
            if (status != "ok") ++failures;

            auto* entry = db.createNewChildElement("ENTRY");
            entry->setAttribute("file", path);
            entry->setAttribute("status", status);
            if (result != nullptr)
                for (auto* child : result->getChildIterator())
                    entry->addChildElement(new XmlElement(*child));

            Logger::writeToLog(status + " | " + path);
        }

        setMessage(db.writeTo(databaseFile())
            ? "Scan complete: " + String(files.size()) + " files, " + String(failures) + " with problems"
            : String("Could not save the plugin library"));
    }

    StringArray files;
    CriticalSection lock;
    String message { "Ready" };
};

struct Row { StringArray cells; };

class MainComponent : public Component, private TableListBoxModel, private Timer
{
public:
    MainComponent()
    {
        for (auto* c : std::initializer_list<Component*> { &scanButton, &cancelButton, &search, &table, &status })
            addAndMakeVisible(c);

        const char* names[] = { "Name", "Manufacturer", "Version", "Category", "Status" };
        const int widths[] = { 260, 180, 90, 180, 120 };
        for (int i = 0; i < 5; ++i)
            table.getHeader().addColumn(names[i], i + 1, widths[i]);
        table.setModel(this);

        search.setTextToShowWhenEmpty("Search plugins", Colours::grey);
        search.onTextChange = [this] { load(); };
        scanButton.onClick = [this] { scanner.begin(); };
        cancelButton.onClick = [this] { scanner.signalThreadShouldExit(); };

        setSize(900, 600);
        load();
        startTimerHz(10);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(10);
        auto top = area.removeFromTop(30);
        scanButton.setBounds(top.removeFromLeft(120));
        cancelButton.setBounds(top.removeFromLeft(100).withTrimmedLeft(8));
        search.setBounds(top.withTrimmedLeft(8));
        status.setBounds(area.removeFromBottom(26));
        table.setBounds(area.withTrimmedTop(8));
    }

private:
    void load()
    {
        rows.clear();
        const auto filter = search.getText();
        auto add = [&](const StringArray& cells)
        {
            if (filter.isEmpty() || cells.joinIntoString(" ").containsIgnoreCase(filter))
                rows.add({ cells });
        };

        if (auto db = parseXML(databaseFile()))
            for (auto* entry : db->getChildIterator())
            {
                const auto state = entry->getStringAttribute("status");
                if (entry->getNumChildElements() == 0)
                    add({ File(entry->getStringAttribute("file")).getFileName(), "", "", "", state });

                for (auto* xml : entry->getChildIterator())
                {
                    PluginDescription d;
                    if (d.loadFromXml(*xml))
                        add({ d.name, d.manufacturerName, d.version, d.category, state });
                }
            }

        table.updateContent();
        table.repaint();
    }

    void timerCallback() override
    {
        const bool running = scanner.isThreadRunning();
        status.setText(scanner.getMessage(), dontSendNotification);
        scanButton.setEnabled(! running);
        cancelButton.setEnabled(running);
        if (wasRunning && ! running) load();
        wasRunning = running;
    }

    int getNumRows() override { return rows.size(); }

    void paintRowBackground(Graphics& g, int, int, int, bool selected) override
    {
        if (selected) g.fillAll(Colours::darkslateblue);
    }

    void paintCell(Graphics& g, int row, int column, int w, int h, bool) override
    {
        if (! isPositiveAndBelow(row, rows.size())) return;
        g.setColour(Colours::white);
        g.drawText(rows.getReference(row).cells[column - 1], 4, 0, w - 8, h, Justification::centredLeft);
    }

    TextButton scanButton { "Scan plugins" }, cancelButton { "Cancel" };
    TextEditor search;
    TableListBox table;
    Label status;
    Array<Row> rows;
    bool wasRunning = false;
    Scanner scanner;
};

class MainWindow : public DocumentWindow
{
public:
    MainWindow() : DocumentWindow("AI Mixing Assistant", Colour(0xff1b1d22), allButtons)
    {
        setUsingNativeTitleBar(true);
        setContentOwned(new MainComponent(), true);
        setResizable(true, false);
        centreWithSize(getWidth(), getHeight());
        setVisible(true);
    }
    void closeButtonPressed() override { JUCEApplication::getInstance()->systemRequestedQuit(); }
};

class App : public JUCEApplication
{
public:
    const String getApplicationName() override { return "AI Mixing Assistant"; }
    const String getApplicationVersion() override { return "0.1.0"; }
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const String&) override
    {
        const auto args = getCommandLineParameterArray();
        if (args.size() == 3 && args[0] == "--scan")
        {
            setApplicationReturnValue(runWorker(args[1].unquoted(), File(args[2].unquoted())));
            quit();
            return;
        }
        logger.reset(FileLogger::createDefaultAppLogger("AIMixingAssistant", "scan.log", "AI Mixing Assistant"));
        Logger::setCurrentLogger(logger.get());
        window = std::make_unique<MainWindow>();
    }

    void shutdown() override
    {
        window.reset();
        Logger::setCurrentLogger(nullptr);
    }

private:
    std::unique_ptr<FileLogger> logger;
    std::unique_ptr<MainWindow> window;
};

START_JUCE_APPLICATION(App)
