#pragma once

// The settings pages' structure (styles.css, settings): the page title, glass sections with their heading, and the
// rows of a label with its help and a control.

#include "layout.hpp"
#include "ui.hpp"

#include <functional>
#include <string>
#include <string_view>

namespace mhf::launcher::ui {

// .page-title: the h2 and its line under it.
int page_title(Ui &ui, Layout &layout, int parent, std::string title, std::string line);

// .glass.section with its h3; rows go in the returned box. Call end_section after the last row.
int section(Ui &ui, Layout &layout, int parent, std::string title);
// .srow:last-child: the last row has no line under it.
void end_section(Layout &layout, int section);

// .srow: the label column on the left, the control (added to `row` by the caller) on the right.
struct Row {
    int row = -1;
    int label = -1; // .slabel: more lines can go under the help
};
// `help` empty: no help line. `label_width` > 0: a fixed label column (flex: 0 0 160px).
Row setting_row(Ui &ui, Layout &layout, int parent, std::string label, std::string help, float label_width = 0);

// .code-box: a code (a friend code; '' shows a dash) and its Copy button.
int code_box(Ui &ui, Layout &layout, int parent, std::string_view key, const std::string &code, std::function<void()> copy,
             bool nav_default = false);

// .row-actions: buttons side by side at a row's right.
int row_actions(Layout &layout, int parent);

} // namespace mhf::launcher::ui
