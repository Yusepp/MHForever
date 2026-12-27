#include "access.hpp"

#ifdef MHF_ACCESSKIT

#include <accesskit.h>

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace mhf::launcher::ui {

namespace {

// Node ids: the window, the status line, then each control's Ui id moved past them.
constexpr accesskit_node_id kRoot = 0, kStatus = 1, kFirst = 2;

accesskit_node_id node_of(int id) { return static_cast<accesskit_node_id>(id) + kFirst; }

accesskit_role role_of(Role r) {
    switch (r) {
    case Role::Button: return ACCESSKIT_ROLE_BUTTON;
    case Role::Switch: return ACCESSKIT_ROLE_SWITCH;
    case Role::Radio: return ACCESSKIT_ROLE_RADIO_BUTTON;
    case Role::Tab: return ACCESSKIT_ROLE_TAB;
    case Role::MenuItem: return ACCESSKIT_ROLE_MENU_ITEM;
    case Role::Slider: return ACCESSKIT_ROLE_SLIDER;
    case Role::TextInput: return ACCESSKIT_ROLE_TEXT_INPUT;
    case Role::Link: return ACCESSKIT_ROLE_LINK;
    }
    return ACCESSKIT_ROLE_BUTTON;
}

// What a frame showed a reader.
struct Snapshot {
    std::vector<Ui::Node> nodes;
    int focus = -1;
    std::string status;
    float density = 1;
    bool operator==(const Snapshot &) const = default;
};

accesskit_node *control(const Ui::Node &n) {
    const Access &a = n.access;
    accesskit_node *node = accesskit_node_new(role_of(a.role));
    accesskit_node_set_bounds(node, {n.rect.x, n.rect.y, n.rect.right(), n.rect.bottom()});
    if (!a.name.empty()) accesskit_node_set_label(node, a.name.c_str());
    if (!a.description.empty()) accesskit_node_set_description(node, a.description.c_str());
    if (n.text) accesskit_node_set_value(node, n.text_value.c_str());
    else if (!a.value.empty()) accesskit_node_set_value(node, a.value.c_str());
    if (a.role == Role::Slider) {
        accesskit_node_set_numeric_value(node, a.number);
        accesskit_node_set_min_numeric_value(node, a.min);
        accesskit_node_set_max_numeric_value(node, a.max);
        if (a.step > 0) accesskit_node_set_numeric_value_step(node, a.step);
    }
    if (a.checked >= 0) {
        if (a.role == Role::Tab) accesskit_node_set_selected(node, a.checked != 0);
        else accesskit_node_set_toggled(node, a.checked != 0 ? ACCESSKIT_TOGGLED_TRUE : ACCESSKIT_TOGGLED_FALSE);
    }
    accesskit_node_add_action(node, ACCESSKIT_ACTION_FOCUS);
    if (n.click) accesskit_node_add_action(node, ACCESSKIT_ACTION_CLICK);
    if (n.steps) {
        accesskit_node_add_action(node, ACCESSKIT_ACTION_INCREMENT);
        accesskit_node_add_action(node, ACCESSKIT_ACTION_DECREMENT);
    }
    if (n.text) accesskit_node_add_action(node, ACCESSKIT_ACTION_SET_VALUE);
    return node;
}

} // namespace

struct Accessibility::Impl {
    SDL_Window *window;
    std::string title;
    Ui &ui;
    Post post;
    std::mutex mutex; // the snapshot: AccessKit asks for the tree from its own thread on Linux
    Snapshot shown;
#if defined(_WIN32)
    struct AdapterDeleter {
        void operator()(accesskit_windows_subclassing_adapter *a) const noexcept {
            if (a != nullptr) accesskit_windows_subclassing_adapter_free(a);
        }
    };
    std::unique_ptr<accesskit_windows_subclassing_adapter, AdapterDeleter> adapter;
#else
    struct AdapterDeleter {
        void operator()(accesskit_unix_adapter *a) const noexcept {
            if (a != nullptr) accesskit_unix_adapter_free(a);
        }
    };
    std::unique_ptr<accesskit_unix_adapter, AdapterDeleter> adapter;
#endif

    // The whole tree (a few dozen nodes: always sent whole).
    accesskit_tree_update *tree() {
        const std::lock_guard lock(mutex);
        const Snapshot &s = shown;
        bool focus_shown = false;
        for (const Ui::Node &n : s.nodes) focus_shown |= n.id == s.focus;
        accesskit_tree_update *update = accesskit_tree_update_with_capacity_and_focus(s.nodes.size() + 2,
                                                                                      focus_shown ? node_of(s.focus) : kRoot);
        accesskit_tree_update_set_tree_info(update, accesskit_tree_info_new(kRoot));
        accesskit_node *root = accesskit_node_new(ACCESSKIT_ROLE_WINDOW);
        accesskit_node_set_label(root, title.c_str());
        accesskit_node_set_transform(root, accesskit_affine_scale(s.density)); // CSS px to the window's pixels
        for (const Ui::Node &n : s.nodes) accesskit_node_push_child(root, node_of(n.id));
        if (!s.status.empty()) accesskit_node_push_child(root, kStatus);
        accesskit_tree_update_push_node(update, kRoot, root);
        for (const Ui::Node &n : s.nodes) accesskit_tree_update_push_node(update, node_of(n.id), control(n));
        if (!s.status.empty()) {
            accesskit_node *status = accesskit_node_new(ACCESSKIT_ROLE_STATUS);
            accesskit_node_set_value(status, s.status.c_str());
            accesskit_node_set_live(status, ACCESSKIT_LIVE_POLITE);
            accesskit_tree_update_push_node(update, kStatus, status);
        }
        return update;
    }

    static accesskit_tree_update *make_tree(void *self) { return static_cast<Impl *>(self)->tree(); }

    // On AccessKit's thread: hand the request to the window's.
    static void act(accesskit_action_request *raw_request, void *self_ptr) {
        struct RequestDeleter {
            void operator()(accesskit_action_request *r) const noexcept { accesskit_action_request_free(r); }
        };
        std::unique_ptr<accesskit_action_request, RequestDeleter> request(raw_request);
        auto *self = static_cast<Impl *>(self_ptr);
        const accesskit_action action = request->action;
        const accesskit_node_id target = request->target_node;
        std::string value;
        if (request->data.has_value && request->data.value.tag == ACCESSKIT_ACTION_DATA_VALUE && request->data.value.value)
            value = request->data.value.value;
        request.reset();
        if (target < kFirst) return;
        const int id = static_cast<int>(target - kFirst);
        Ui &ui = self->ui;
        self->post([&ui, action, id, value = std::move(value)]() mutable {
            switch (action) {
            case ACCESSKIT_ACTION_FOCUS: ui.focus_id(id); break;
            case ACCESSKIT_ACTION_CLICK: ui.press(id); break;
            case ACCESSKIT_ACTION_INCREMENT: ui.step_id(id, 1); break;
            case ACCESSKIT_ACTION_DECREMENT: ui.step_id(id, -1); break;
            case ACCESSKIT_ACTION_SET_VALUE: ui.set_text(id, std::move(value)); break;
            default: break;
            }
        });
    }

    static void deactivated(void *) {}

    void send() {
#if defined(_WIN32)
        if (accesskit_windows_queued_events *events =
                accesskit_windows_subclassing_adapter_update_if_active(adapter.get(), make_tree, this))
            accesskit_windows_queued_events_raise(events);
#else
        accesskit_unix_adapter_update_if_active(adapter.get(), make_tree, this);
#endif
    }
};

Accessibility::Accessibility(SDL_Window *window, std::string title, Ui &ui, Post post)
    : impl_(std::make_unique<Impl>(window, std::move(title), ui, std::move(post))) {
    Impl *i = impl_.get();
#if defined(_WIN32)
    auto *hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    i->adapter.reset(accesskit_windows_subclassing_adapter_new(hwnd, Impl::make_tree, i, Impl::act, i));
#else
    i->adapter.reset(accesskit_unix_adapter_new(Impl::make_tree, i, Impl::act, i, Impl::deactivated, i));
    window_moved();
#endif
}

Accessibility::~Accessibility() = default;

void Accessibility::update(float density) {
    if (!impl_->adapter) return;
    Snapshot now{impl_->ui.nodes(), impl_->ui.focused(), impl_->ui.status_text(), density};
    {
        const std::lock_guard lock(impl_->mutex);
        if (now == impl_->shown) return;
        impl_->shown = std::move(now);
    }
    impl_->send();
}

void Accessibility::window_focus([[maybe_unused]] bool focused) {
#if !defined(_WIN32)
    if (impl_->adapter) accesskit_unix_adapter_update_window_focus_state(impl_->adapter.get(), focused);
#endif
}

void Accessibility::window_moved() {
#if !defined(_WIN32)
    if (!impl_->adapter) return;
    SDL_Window *w = impl_->window;
    int x = 0, y = 0, width = 0, height = 0, top = 0, left = 0, bottom = 0, right = 0;
    SDL_GetWindowPosition(w, &x, &y);
    SDL_GetWindowSize(w, &width, &height);
    SDL_GetWindowBordersSize(w, &top, &left, &bottom, &right);
    const accesskit_rect outer{static_cast<double>(x - left), static_cast<double>(y - top), static_cast<double>(x + width + right),
                               static_cast<double>(y + height + bottom)};
    const accesskit_rect inner{static_cast<double>(x), static_cast<double>(y), static_cast<double>(x + width),
                               static_cast<double>(y + height)};
    accesskit_unix_adapter_set_root_window_bounds(impl_->adapter.get(), outer, inner);
#endif
}

} // namespace mhf::launcher::ui

#else // no AccessKit

namespace mhf::launcher::ui {

struct Accessibility::Impl {};
Accessibility::Accessibility(SDL_Window *, std::string, Ui &, Post) {}
Accessibility::~Accessibility() = default;
void Accessibility::update(float) {}
void Accessibility::window_focus(bool) {}
void Accessibility::window_moved() {}

} // namespace mhf::launcher::ui

#endif
