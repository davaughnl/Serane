// Commands that only change files in the workspace, which undo can put back (see SPEC.md, Approvals).
#pragma once

#include <string>
#include <vector>

namespace ax {

// Whether one command's words only change ordinary files in `root`: rm, rmdir, mv, cp, chmod, sed -i, tee, and
// local git commands such as add, commit, checkout and stash. Relative paths are resolved against every folder in
// `dirs`, since an earlier cd may or may not have taken effect, and must stay in `root` from each of them. Nothing
// hidden or secret, and never `root` itself. Options are checked against a list, so one that runs a program or
// writes elsewhere asks.
bool workspace_change(const std::vector<std::string>& words, const std::vector<std::string>& dirs,
                      const std::string& root);

// Whether a sed script only edits text: s/// with flags g, I, i, p or a number, and d, p or = after line
// addresses. Nothing that writes a file (w, s///w) or runs a program (e, s///e).
bool sed_edit_script(const std::string& script);

}  // namespace ax
