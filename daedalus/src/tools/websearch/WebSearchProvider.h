#pragma once
#include <daedalus/settings.h>
#include <workbench/WebSearchProvider.h>
namespace daedalus {
using workbench::WebSearchResult;
using workbench::WebSearchResults;
using workbench::WebSearchProvider;
using workbench::WebSearchFailure;
using workbench::WebSearchOutcome;
using workbench::web_search_html_to_text;
using workbench::web_search_provider_ids;
using workbench::make_web_search_provider;
using workbench::run_web_search_chain;
using workbench::load_web_search_chain;
using workbench::web_search_startup_status;
using workbench::parse_duckduckgo_html;
using workbench::parse_bing_html;
using workbench::parse_brave_response;
using workbench::parse_tavily_response;
using workbench::parse_exa_response;
using workbench::parse_firecrawl_response;
using workbench::parse_serper_response;
using workbench::parse_serpapi_response;
using workbench::parse_searxng_response;
}
