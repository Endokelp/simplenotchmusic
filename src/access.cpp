// The window's parts for screen readers: one MSAA object, which Windows also bridges to UI Automation.
#include "notch.h"

#include <oleacc.h>

template <>
inline bool winrt::is_guid_of<IAccessible>(winrt::guid const& id) noexcept {
    return winrt::is_guid_of<IAccessible, IDispatch>(id);
}

namespace notch {
namespace {

HRESULT Copy(const std::wstring& text, BSTR* out) {
    if (text.empty()) return S_FALSE;
    *out = SysAllocString(text.c_str());
    return *out ? S_OK : E_OUTOFMEMORY;
}

void Number(long value, VARIANT* out) {
    out->vt = VT_I4;
    out->lVal = value;
}

// The calls arrive on the screen reader's threads. The app is only read and changed on the window's.
struct Accessible : winrt::implements<Accessible, IAccessible> {
    Accessible(HWND window, const AccessHost& host) : window_(window), host_(host) {}

    // IDispatch is for scripts; screen readers use the vtable.
    HRESULT __stdcall GetTypeInfoCount(UINT* count) noexcept override {
        *count = 0;
        return S_OK;
    }
    HRESULT __stdcall GetTypeInfo(UINT, LCID, ITypeInfo**) noexcept override { return E_NOTIMPL; }
    HRESULT __stdcall GetIDsOfNames(REFIID, LPOLESTR*, UINT, LCID, DISPID*) noexcept override { return E_NOTIMPL; }
    HRESULT __stdcall Invoke(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) noexcept override {
        return E_NOTIMPL;
    }

    HRESULT __stdcall get_accParent(IDispatch** parent) noexcept override {
        return AccessibleObjectFromWindow(window_, static_cast<DWORD>(OBJID_WINDOW), __uuidof(IDispatch),
                                          reinterpret_cast<void**>(parent));
    }
    HRESULT __stdcall get_accChildCount(long* count) noexcept override {
        std::vector<Control> controls;
        const bool read = OnWindow([&] { controls = host_.controls(); });
        *count = static_cast<long>(controls.size());
        return read ? S_OK : CO_E_OBJNOTCONNECTED;
    }
    HRESULT __stdcall get_accChild(VARIANT child, IDispatch** object) noexcept override {
        *object = nullptr;
        Control control;
        const HRESULT found = Find(child, control);
        if (FAILED(found)) return found;
        if (child.lVal == CHILDID_SELF) return E_INVALIDARG;
        return control.target.part == Part::Field ? Field(object) : S_FALSE;
    }
    HRESULT __stdcall get_accName(VARIANT child, BSTR* name) noexcept override {
        *name = nullptr;
        Control control;
        const HRESULT found = Find(child, control);
        return FAILED(found) ? found : Copy(control.name, name);
    }
    HRESULT __stdcall get_accValue(VARIANT child, BSTR* value) noexcept override {
        *value = nullptr;
        Control control;
        const HRESULT found = Find(child, control);
        return FAILED(found) ? found : Copy(control.value, value);
    }
    HRESULT __stdcall get_accDefaultAction(VARIANT child, BSTR* action) noexcept override {
        *action = nullptr;
        Control control;
        const HRESULT found = Find(child, control);
        return FAILED(found) ? found : Copy(control.action, action);
    }
    HRESULT __stdcall get_accRole(VARIANT child, VARIANT* role) noexcept override {
        VariantInit(role);
        Control control;
        const HRESULT found = Find(child, control);
        if (SUCCEEDED(found)) Number(control.role, role);
        return found;
    }
    HRESULT __stdcall get_accState(VARIANT child, VARIANT* state) noexcept override {
        VariantInit(state);
        Control control;
        const HRESULT found = Find(child, control);
        if (SUCCEEDED(found)) Number(control.state, state);
        return found;
    }

    HRESULT __stdcall get_accFocus(VARIANT* focus) noexcept override {
        VariantInit(focus);
        std::vector<Control> controls;
        if (!OnWindow([&] { controls = host_.controls(); })) return CO_E_OBJNOTCONNECTED;
        for (size_t i = 0; i < controls.size(); ++i) {
            if (controls[i].state & STATE_SYSTEM_FOCUSED) Point(controls[i].target.part, static_cast<long>(i + 1), focus);
        }
        return S_OK;
    }
    HRESULT __stdcall accHitTest(long x, long y, VARIANT* hit) noexcept override {
        VariantInit(hit);
        long found = -1;
        Part part = Part::None;
        const bool read = OnWindow([&] {
            const POINT point{x, y};
            const std::vector<Control> controls = host_.controls();
            for (size_t i = controls.size(); i-- > 0;) {  // a remove button lies on its row and comes after it
                const RECT box = host_.box(controls[i].target);
                if (!PtInRect(&box, point)) continue;
                found = static_cast<long>(i + 1);
                part = controls[i].target.part;
                return;
            }
            RECT window{};
            GetWindowRect(window_, &window);
            if (PtInRect(&window, point)) found = CHILDID_SELF;
        });
        if (!read) return CO_E_OBJNOTCONNECTED;
        if (found < 0) return S_FALSE;
        Point(part, found, hit);
        return S_OK;
    }
    HRESULT __stdcall accLocation(long* left, long* top, long* width, long* height, VARIANT child) noexcept override {
        *left = *top = *width = *height = 0;
        Control control;
        const HRESULT found = Find(child, control);
        if (FAILED(found)) return found;
        RECT box{};
        const bool read = OnWindow([&] {
            if (child.lVal == CHILDID_SELF) GetWindowRect(window_, &box);
            else box = host_.box(control.target);
        });
        if (!read) return CO_E_OBJNOTCONNECTED;
        *left = box.left;
        *top = box.top;
        *width = box.right - box.left;
        *height = box.bottom - box.top;
        return IsRectEmpty(&box) ? S_FALSE : S_OK;
    }
    HRESULT __stdcall accDoDefaultAction(VARIANT child) noexcept override {
        if (child.vt != VT_I4) return E_INVALIDARG;
        HRESULT result = E_INVALIDARG;
        const bool ran = OnWindow([&] {  // found and pressed in one go, so the rows cannot shift in between
            const std::vector<Control> controls = host_.controls();
            if (child.lVal < 1 || child.lVal > static_cast<long>(controls.size())) return;
            const Control& control = controls[child.lVal - 1];
            result = DISP_E_MEMBERNOTFOUND;
            if (control.action.empty() || (control.state & STATE_SYSTEM_UNAVAILABLE)) return;
            host_.act(control.target);
            result = S_OK;
        });
        return ran ? result : CO_E_OBJNOTCONNECTED;
    }

    HRESULT __stdcall get_accSelection(VARIANT* selection) noexcept override {
        VariantInit(selection);
        return S_OK;
    }
    HRESULT __stdcall accSelect(long, VARIANT) noexcept override { return DISP_E_MEMBERNOTFOUND; }
    HRESULT __stdcall accNavigate(long, VARIANT, VARIANT*) noexcept override { return E_NOTIMPL; }
    HRESULT __stdcall get_accDescription(VARIANT, BSTR*) noexcept override { return DISP_E_MEMBERNOTFOUND; }
    HRESULT __stdcall get_accHelp(VARIANT, BSTR*) noexcept override { return DISP_E_MEMBERNOTFOUND; }
    HRESULT __stdcall get_accHelpTopic(BSTR*, VARIANT, long*) noexcept override { return DISP_E_MEMBERNOTFOUND; }
    HRESULT __stdcall get_accKeyboardShortcut(VARIANT, BSTR*) noexcept override { return DISP_E_MEMBERNOTFOUND; }
    HRESULT __stdcall put_accName(VARIANT, BSTR) noexcept override { return E_NOTIMPL; }
    HRESULT __stdcall put_accValue(VARIANT, BSTR) noexcept override { return E_NOTIMPL; }

private:
    // False once the window is gone. SendMessage has no time limit, so `work` never outlives this call.
    bool OnWindow(std::function<void()> work) const {
        return SendMessageW(window_, WM_NOTCH_CALL, 0, reinterpret_cast<LPARAM>(&work)) != 0;
    }

    // The object itself (CHILDID_SELF) or one of its children.
    HRESULT Find(const VARIANT& child, Control& out) const {
        if (child.vt != VT_I4 || child.lVal < 0) return E_INVALIDARG;
        HRESULT result = E_INVALIDARG;
        const bool ran = OnWindow([&] {
            if (child.lVal == CHILDID_SELF) {
                out = {{}, ROLE_SYSTEM_PANE, 0, host_.name(), {}, {}};
                result = S_OK;
                return;
            }
            std::vector<Control> controls = host_.controls();
            if (child.lVal > static_cast<long>(controls.size())) return;
            out = std::move(controls[child.lVal - 1]);
            result = S_OK;
        });
        return ran ? result : CO_E_OBJNOTCONNECTED;
    }

    // The field is the real EDIT control, which brings its own text, caret and selection.
    HRESULT Field(IDispatch** object) const {
        const HWND edit = FindWindowExW(window_, nullptr, L"EDIT", nullptr);
        if (!edit) return S_FALSE;
        return AccessibleObjectFromWindow(edit, static_cast<DWORD>(OBJID_CLIENT), __uuidof(IDispatch), reinterpret_cast<void**>(object));
    }

    // Names a child in an answer: the field by its own object, anything else by number.
    void Point(Part part, long child, VARIANT* out) const {
        if (part == Part::Field && Field(&out->pdispVal) == S_OK) out->vt = VT_DISPATCH;
        else Number(child, out);
    }

    HWND window_;
    const AccessHost& host_;
};

}  // namespace

LRESULT OnGetObject(HWND window, WPARAM wparam, LPARAM lparam, const AccessHost& host) {
    if (static_cast<long>(lparam) != OBJID_CLIENT) return DefWindowProcW(window, WM_GETOBJECT, wparam, lparam);
    const auto object = winrt::make<Accessible>(window, host);
    return LresultFromObject(__uuidof(IAccessible), wparam, object.get());
}

}  // namespace notch
