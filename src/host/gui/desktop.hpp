#pragma once
#include "bridge.hpp"
#include "log_text.hpp"
#include "platform.hpp"
#include "task.hpp"
#include "ui_tree.hpp"
#include "virtual_list.hpp"
#include <array>
#include <deque>
#include <memory>
#include <set>

namespace nl::gui {

    class Desktop final : public Rml::EventListener {
    public:
        Desktop(Platform& platform, Rml::Context& context, Rml::ElementDocument& doc, Preview& preview, bool demo);
        ~Desktop() override;
        void ProcessEvent(Rml::Event& e) override;
        void action(const std::string& id);
        void dispatch();
        void receive();
        void update(float dpi);
        bool key(const KeyPress& press);
        bool mouse(Pointer event, int x, int y); // pixels
        Hit  hit(int x, int y);
        void cancelDrag();
        void theme();
        void dismissPopups();
        void visible(bool show);
        void tick();
        void stress();
        // Task bar entry points; public so the smoke test can drive them without a device.
        void        beginTask(const std::string& title, const std::string& stage, bool quiet = false);
        void        result(Reply r);
        bool        taskRunning() const { return task_.running; }
        std::size_t logBindings() const { return logs_.bindings; }
        std::size_t logViews() const { return logs_.views(); }
        std::string selectedText() const { return logs_.selected() ? logs_.selected()->text : std::string(); }

    private:
        Platform&               platform_;
        Rml::Context&           context_;
        Rml::ElementDocument&   doc_;
        Preview&                preview_;
        VirtualList             logs_, runs_;
        Workspace               workspace_;
        std::filesystem::path   file_;
        std::unique_ptr<Bridge> bridge_;
        float                   dpi_     = 1;
        int                     page_    = 0;
        bool                    editing_ = false, live_ = false, visible_ = true, setting_ = false, readOnly_ = false;
        std::optional<std::size_t>                       editIndex_;
        Environment                                      draft_;
        std::deque<std::string>                          actions_;
        std::vector<std::pair<std::string, std::string>> choices_;
        std::vector<std::string>                         matches_;
        int                                              match_ = 0;
        std::string                                      drag_;
        int                                              dragX_ = 0, dragY_ = 0, oldWidth_ = 0;
        Json                                             devices_ = Json::array();
        std::string                                      device_, screen_, lastOutput_;
        std::set<std::string>                            sessions_;
        Args                                             previewArgs_;
        std::string                                      previewTarget_;
        bool                                             maximized_ = false;
        std::uint64_t                                    since_ = 0;
        bool                                             pull_  = false;
        Args                                             treeArgs_, pendingSync_;
        std::string                                      syncTarget_;
        std::size_t                                      unseen_ = 0;
        std::string                                      activityId_;
        // The performance page: frame rate readings and one sample of the game's Python functions.
        struct PerfRow {
            Rml::Element* element = nullptr;
            std::size_t   row     = static_cast<std::size_t>(-1);
        };
        Json                     profile_;
        std::vector<std::size_t> perfRows_;
        std::vector<PerfRow>     perfViews_;
        std::deque<std::pair<float, bool>> fps_; // reading, taken while sampling
        std::string              perfSort_ = "own", sampleSide_;
        int                      perfPicked_ = -1, sampleSeconds_ = 10;
        double                   sampleEnd_ = 0, perfMost_ = 0;
        bool sampling_ = false, stopping_ = false, modOnly_ = true, perfDirty_ = true, fpsDirty_ = true;
        // The UI debugger. Its rows are a small pool over the tree, like the log list.
        struct TreeRow {
            Rml::Element* element = nullptr;
            std::size_t   row     = UiTree::none;
        };
        UiTree               tree_;
        std::vector<TreeRow> treeViews_;
        std::size_t          selected_ = UiTree::none, hovered_ = UiTree::none, revealControl_ = UiTree::none;
        std::size_t          treeTotal_ = 0;
        double               canvasW_ = 0, canvasH_ = 0;
        std::array<float, 4> stageRect_{};
        int                  nextPage_ = -1;
        bool wantPage_ = false, pageInFlight_ = false, dropPage_ = false, treeDirty_ = true, propsDirty_ = true;
        bool   outlines_  = false;
        double dismissAt_ = 0; // a successful task bar leaves on its own
        struct Task {
            std::string title, detail, raw;
            bool        running = false, quiet = false;
            double      started = 0;
        };
        Task        task_;
        std::string rawOutput_;
        bool        quietInFlight_ = false; // a background read holds the bridge; operations queue behind it
        // The workbench is for watching, so logs follow the game unless the user pauses them.
        bool        wantLive_ = true;
        bool        taskShown_ = false; // the result panel holds the last task's output
        // Worlds on the selected phone and the ones ticked for deletion.
        Json                  worlds_ = Json::array();
        std::set<std::string> picked_;
        std::string           defaultWorld_;
        bool                  listingWorlds_ = false, worldsStale_ = false;
        // Severity filter of the log page (empty shows everything) and the record in the side panel.
        std::string           level_, recordCopy_;
        std::filesystem::path recordFile_;
        ErrorGroups           groups_;
        Args        queued_;
        bool        showRaw_ = false;
        double      aspect_  = 0;
        struct MenuItem {
            std::string label, action, hint;
            bool        checked = false;
        };
        std::string           menuAnchor_, previewOperation_;
        std::string           hintTarget_;
        double                hintSince_ = 0;
        std::vector<MenuItem> menuItems_;
        int                   menuCursor_ = -1;
        std::optional<bool>   dark_;
        void                  toggleMenu(const std::string& anchor);
        void                  closeMenu();
        bool                  menuKey(Key key);
        void                  hint();
        Rml::Element*         el(const std::string& id) const;
        std::string           value(const std::string& id) const;
        void                  value(const std::string& id, const std::string& v);
        void                  text(const std::string& id, const std::string& v);
        void                  show(const std::string& id, bool visible);
        bool                  confirm(const std::string& question);
        void                  output(const std::string& title, const std::string& body, const std::string& raw = {});
        void                  renderOutput();
        void                  showRecord(const VirtualList& list);
        void                  closeRecord();
        void                  loadWorlds();
        void                  showWorlds(const Json& data);
        void                  renderWorlds();
        void                  removeWorlds();
        // Names of the projects whose target is this world.
        std::string           projectsUsing(const std::string& world) const;
        // A file named by a log line, only if it lies inside an enabled Mod directory.
        std::filesystem::path modFile(const std::string& name) const;
        void                  finishTask(const Report& report, const std::string& raw = {});
        void                  taskBusy(bool busy);
        void                  send(Args args);
        void                  fitStage();
        void                  resetInspector();
        void                  inspect(const Json& data, bool append);
        void                  treeHeader();
        void                  refreshControl(const Json& control);
        void                  loadPage();
        void                  renderOutlines();
        void                  selectControl(std::size_t control, bool reveal);
        std::string           selectedPath() const;
        bool                  pointAt(Rml::Element* target, float x, float y, bool click);
        bool                  inspectorKey(Key key);
        void                  syncInspector();
        void                  syncTree();
        float                 rowWidth(std::size_t control) const;
        void                  scrollTree(float wheel);
        void                  syncMarks();
        void                  syncProperties();
        void                  dismissTask();
        void                  notice(const std::string& message);
        void                  persist();
        void                  layout();
        void                  environments();
        void                  edit(bool fresh);
        void                  readDraft();
        void                  directories();
        void                  saveDraft();
        void                  switchPage(int n);
        void                  search();
        void                  renderChoice();
        void                  setDevices(const Json& devices);
        void                  selectDevice(const std::string& id);
        std::string           world() const;
        std::string           target() const;
        void                  filter();
        void                  readLogs();
        void                  appendLogs(const Json& data);
        void                  history(const Json& event);
        void                  resetPerf();
        void                  sample();
        void                  stopSample();
        void                  profileResult(const Reply& r);
        void                  sortProfile();
        void                  addFps(double fps);
        void                  syncFps();
        void                  syncProfile();
        void                  summarize();
        bool                  pickProfileRow(Rml::Element* target);
        bool                  perfAction(const std::string& id);
        bool                  watchingFps() const;
        void                  request(Args args);
        enum class Mode { Direct, Preview, ConfirmPreview };
        void operate(const std::string& op, Mode mode);
        void replacePreview(Preview next);
        void code();
        void schedule();
    };
} // namespace nl::gui
