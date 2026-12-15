#pragma once
#include "BaseTool.h"
#include "core/SecondBrain.h"
#include <workbench/BrainService.h>
class BrainTool : public BaseTool, public workbench::BrainService {
public:
    std::string get_name() const override { return BrainService::get_name(); }
    std::string get_description() const override { return BrainService::get_description(); }
    json get_definition() const override { return BrainService::get_definition(); }
    json execute(const json& args, FileIO&) override;
};
