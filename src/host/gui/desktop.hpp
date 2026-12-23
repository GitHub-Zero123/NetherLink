#pragma once
#include "bridge.hpp"
#include "virtual_list.hpp"
#include <deque>
#include <memory>
#include <set>

namespace nl::gui {

    class Desktop final : public Rml::EventListener {
    public:
        Desktop(HWND window, Rml::Context& context, Rml::ElementDocument& doc, Preview& preview, bool demo);
        ~Desktop() override;
        void        ProcessEvent(Rml::Event& e) override;
        void        action(const std::string& id);
        void        dispatch();
        void        receive();
        void        update(float dpi);
        bool        key(WPARAM key);
        bool        mouse(UINT msg, int x, int y);
        int         hit(int x, int y);
        void        cancelDrag();
        void        theme();
        void        visible(bool show);
        void        tick();
        void        stress();
        std::size_t logBindings() const { return logs_.bindings; }
        std::size_t logViews() const { return logs_.views(); }

    private:
        HWND                    window_;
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
        Json                                             devices_ = Json::array(), controls_ = Json::array();
        std::string                                      device_, screen_, lastOutput_;
        std::set<std::string>                            sessions_;
        Args                                             previewArgs_;
        std::string                                      previewTarget_;
        bool                                             maximized_ = false;
        std::string                                      selectedPath_;
        std::uint64_t                                    since_ = 0;
        int                                              next_  = -1;
        bool                                             pull_  = false;
        Args                                             treeArgs_, pendingSync_;
        std::string                                      syncTarget_;
        std::deque<std::pair<std::string, double>>       timings_;
        std::size_t                                      frames_ = 0;
        std::size_t                                      unseen_ = 0;
        std::string                                      activityId_;
        Rml::Element*                                    el(const std::string& id) const;
        std::string                                      value(const std::string& id) const;
        void                                             value(const std::string& id, const std::string& v);
        void                                             text(const std::string& id, const std::string& v);
        void                                             show(const std::string& id, bool visible);
        bool                                             confirm(const std::string& question);
        void                                             output(const std::string& title, const std::string& body);
        void                                             notice(const std::string& message);
        void                                             persist();
        void                                             layout();
        void                                             environments();
        void                                             edit(bool fresh);
        void                                             readDraft();
        void                                             directories();
        void                                             saveDraft();
        void                                             switchPage(int n);
        void                                             search();
        void                                             renderChoice();
        void                                             setDevices(const Json& devices);
        void                                             selectDevice(const std::string& id);
        std::string                                      world() const;
        std::string                                      target() const;
        void                                             filter();
        void                                             readLogs();
        void                                             appendLogs(const Json& data);
        void                                             history(const Json& event);
        void                                             stats();
        void                                             request(Args args);
        void                                             operate(bool preview);
        void                                             inspect(const Json& data);
        void                                             replacePreview(Preview next);
        void                                             code();
        void                                             result(Reply r);
        void                                             schedule();
    };
} // namespace nl::gui
