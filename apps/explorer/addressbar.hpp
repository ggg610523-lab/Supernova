// Explorer's address bar: a breadcrumb of clickable folder segments that turns into a text field when
// the empty part is clicked (or Ctrl+L is pressed).
#pragma once

#include <mayonnaise/mayonnaise.hpp>

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace explorer {

/// Inline path editor: Enter commits, Escape cancels, losing focus commits.
class AddressField : public mayo::TextFieldView {
public:
    AddressField();
    std::function<void(bool commit)> onEnd;
    bool onKeyDown(const mayo::KeyEvent& e) override;
    bool onTextInput(const mayo::TextInputEvent& e) override { return mayo::TextFieldView::onTextInput(e); }
    void onFocusChanged(bool focused) override;
    void finish(bool commit);
    void begin();

private:
    bool m_done = false;
};

class AddressBarView : public mayo::Widget {
public:
    AddressBarView();

    void setPath(const std::string& path);
    [[nodiscard]] const std::string& path() const { return m_path; }
    std::function<void(const std::string& path)> onNavigate;
    /// Runs after an edit (committed or cancelled), so the window can give the list its keyboard back.
    std::function<void()> onEditFinished;

    void beginEdit();
    [[nodiscard]] bool editing() const { return m_editing; }

    mayo::Size measureContent(mayo::Size available) override { return {available.width, 30}; }
    [[nodiscard]] bool expandsContent(mayo::Axis axis) const override { return axis == mayo::Axis::Horizontal; }
    [[nodiscard]] bool isInteractive() const override { return true; }
    void draw(mayo::Painter& painter) override;
    void arrangeContent(const mayo::Rect& content) override;
    bool onPointerDown(const mayo::PointerEvent& e) override;
    void onPointerMove(const mayo::PointerEvent& e) override;
    void onPointerLeave() override;

private:
    struct Segment {
        std::string path;
        std::string title;
    };
    void endEdit(bool commit);

    std::string m_path;
    std::shared_ptr<AddressField> m_field;
    std::vector<Segment> m_laidOut;
    std::vector<mayo::Rect> m_rects;
    int m_hover = -1;
    bool m_editing = false;
};

}  // namespace explorer
