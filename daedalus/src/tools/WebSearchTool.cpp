#include "WebSearchTool.h"
#include <workbench/SharedTools.h>
json WebSearchTool::get_definition() const { return workbench::search_definition(); }
json WebSearchTool::execute(const json& args, FileIO&) { return workbench::run_search(args); }
