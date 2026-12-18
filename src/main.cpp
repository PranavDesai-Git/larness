import std;
import config;
import sys;
import json;
import llama_wrap;
import undo;
import search;
import memory;
import probe;
import shell;
import llm;
import tools;

int main() {
    const auto env = probe::gather();
    std::println("larness llm+tools linked ok | distro={} | tools_prompt_bytes={}",
                 env.distro, tools::definitions_prompt().size());
    return 0;
}
