#include "BrainTool.h"
#include <workbench/SharedTools.h>
json BrainTool::execute(const json& args, FileIO&) { return workbench::run_brain(args); }
