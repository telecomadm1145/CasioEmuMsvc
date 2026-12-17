#include <algorithm>
#include <cctype>
#include <cstdio>
#include <vector>
#include "Chipset/Chipset.hpp"
#include "LabelViewer.h"
#include "Models.h"
#include "Ui.hpp"
#include "imgui/imgui.h"
#include "stringhelper.h"

namespace {
	std::string ToLowerAscii(std::string_view s) {
		std::string out(s);
		std::transform(out.begin(), out.end(), out.begin(),
			[](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
		return out;
	}
}

void LabelViewer::RenderCore() {
	ImGui::TextUnformatted("Search:");
	ImGui::SameLine();
	ImGui::InputText("##labelsearch", m_SearchBuf, sizeof(m_SearchBuf));

	std::string filter = ToLowerAscii(m_SearchBuf);

	const auto& abs_syms = m_emu->chipset.abs_symbols;
	const bool has_abs = m_emu->chipset.rom_format != casioemu::AbsFormat::Unknown;
	if (!abs_syms.empty() || !g_labels.empty()) {
		UIHelpers::SectionHeader("Label.SymbolsHeader"_lc);
		if (has_abs) {
			ImGui::TextDisabled("ABS (%s / %s) - %zu symbols",
				casioemu::AbsFormatName(m_emu->chipset.rom_format),
				m_emu->chipset.rom_target_name.c_str(),
				abs_syms.size());
		}

		struct SymbolRow {
			uint32_t address = 0;
			const char* kind = "CODE";
			UIHelpers::JumpTarget jump = UIHelpers::JumpTarget::Code;
			std::string name;
			bool is_local = false;
			uint32_t size = 0;
		};
		std::vector<SymbolRow> filtered;
		if (!abs_syms.empty()) {
			filtered.reserve(abs_syms.size());
			for (const auto& sym : abs_syms) {
				const char* kind = casioemu::AbsSymbolSpaceName(sym.space);
				char addr_str[16];
				std::snprintf(addr_str, sizeof(addr_str), "%05X", sym.address);
				if (!filter.empty()) {
					if (ToLowerAscii(sym.name).find(filter) == std::string::npos &&
						ToLowerAscii(addr_str).find(filter) == std::string::npos &&
						ToLowerAscii(kind).find(filter) == std::string::npos) {
						continue;
					}
				}
				const bool is_code_like = (sym.space == casioemu::AbsSymbolSpace::Code ||
					sym.space == casioemu::AbsSymbolSpace::Table);
				filtered.push_back(SymbolRow{
					sym.address,
					kind,
					is_code_like ? UIHelpers::JumpTarget::Code : UIHelpers::JumpTarget::Memory,
					sym.name,
					sym.is_local,
					sym.size,
				});
			}
		}
		else {
			filtered.reserve(g_labels.size());
			for (const auto& lb : g_labels) {
				char addr_str[16];
				std::snprintf(addr_str, sizeof(addr_str), "%05X", lb.address);
				if (!filter.empty()) {
					if (ToLowerAscii(lb.name).find(filter) == std::string::npos &&
						ToLowerAscii(addr_str).find(filter) == std::string::npos) {
						continue;
					}
				}
				filtered.push_back(SymbolRow{
					lb.address,
					"CODE",
					UIHelpers::JumpTarget::Code,
					lb.name,
					false,
					0,
				});
			}
		}

		const ImGuiTableFlags sym_flags = pretty_table |
			(filtered.size() > 12 ? ImGuiTableFlags_ScrollY : ImGuiTableFlags_None);
		const ImVec2 sym_size = filtered.size() > 12
			? ImVec2(0.0f, ImGui::GetTextLineHeightWithSpacing() * 14.0f)
			: ImVec2(0.0f, 0.0f);
		if (ImGui::BeginTable("##abs_symbols_table", 4, sym_flags, sym_size)) {
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn("Copy", ImGuiTableColumnFlags_WidthFixed, 45.0f);
			ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 56.0f);
			ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 80.0f);
			ImGui::TableSetupColumn("Symbol", ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableHeadersRow();

			ImGuiListClipper clipper;
			clipper.Begin(static_cast<int>(filtered.size()));
			while (clipper.Step()) {
				for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
					const auto& item = filtered[static_cast<size_t>(row)];
					char addr_str[16];
					std::snprintf(addr_str, sizeof(addr_str), "%05X", item.address);

					ImGui::TableNextRow();
					ImGui::PushID(row);

					ImGui::TableNextColumn();
					if (ImGui::SmallButton("Copy")) {
						ImGui::SetClipboardText(addr_str);
					}

					ImGui::TableNextColumn();
					ImGui::TextDisabled("%s", item.kind);

					ImGui::TableNextColumn();
					UIHelpers::ClickableAddress(item.address, item.jump);

					ImGui::TableNextColumn();
					ImGui::TextUnformatted(item.name.c_str());
					if (item.is_local || item.size > 0) {
						ImGui::SameLine();
						if (item.is_local && item.size > 0)
							ImGui::TextDisabled("[local, %u B]", item.size);
						else if (item.is_local)
							ImGui::TextDisabled("[local]");
						else
							ImGui::TextDisabled("[%u B]", item.size);
					}

					ImGui::PopID();
				}
			}
			ImGui::EndTable();
		}
	}

	UIHelpers::SectionHeader("Label.GeneralHeader"_lc);

	auto labels = casioemu::GetCommonMemLabels(m_emu->hardware_id);
	std::sort(labels.begin(), labels.end());

	if (ImGui::BeginTable("##labels_table", 3, pretty_table)) {
		ImGui::TableSetupColumn("Copy", ImGuiTableColumnFlags_WidthFixed, 45.0f);
		ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 80.0f);
		ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableHeadersRow();

		int i = 40;
		for (const auto& lb : labels) {
			std::string desc_lower = lb.desc;
			std::transform(desc_lower.begin(), desc_lower.end(), desc_lower.begin(), ::tolower);
			char addr_str[16];
			sprintf(addr_str, "%X", (unsigned int)lb.start);
			std::string addr_lower(addr_str);
			std::transform(addr_lower.begin(), addr_lower.end(), addr_lower.begin(), ::tolower);

			if (!filter.empty() && 
				desc_lower.find(filter) == std::string::npos && 
				addr_lower.find(filter) == std::string::npos) {
				continue;
			}

			ImGui::TableNextRow();

			ImGui::TableNextColumn();
			ImGui::PushID(i++);
			if (ImGui::SmallButton("Copy")) {
				ImGui::SetClipboardText(addr_str);
			}
			ImGui::PopID();

			ImGui::TableNextColumn();
			UIHelpers::ClickableAddress(lb.start);

			ImGui::TableNextColumn();
			std::string desc = lb.desc;
			ltrim(desc);
			ImGui::TextUnformatted(desc.c_str());
		}
		ImGui::EndTable();
	}

	UIHelpers::SectionHeader("Label.SfrsHeader"_lc);

	auto regs = me_mmu->GetRegions();
	std::sort(regs.begin(), regs.end(), [](casioemu::MMURegion* a, casioemu::MMURegion* b) { return a->base < b->base; });

	if (ImGui::BeginTable("##regs_table", 3, pretty_table)) {
		ImGui::TableSetupColumn("Copy", ImGuiTableColumnFlags_WidthFixed, 45.0f);
		ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 80.0f);
		ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableHeadersRow();

		int i = 1000;
		for (auto lb : regs) {
			std::string desc_lower = lb->description;
			std::transform(desc_lower.begin(), desc_lower.end(), desc_lower.begin(), ::tolower);
			char addr_str[16];
			sprintf(addr_str, "%X", (unsigned int)lb->base);
			std::string addr_lower(addr_str);
			std::transform(addr_lower.begin(), addr_lower.end(), addr_lower.begin(), ::tolower);

			if (!filter.empty() && 
				desc_lower.find(filter) == std::string::npos && 
				addr_lower.find(filter) == std::string::npos) {
				continue;
			}

			ImGui::TableNextRow();

			ImGui::TableNextColumn();
			ImGui::PushID(i++);
			if (ImGui::SmallButton("Copy")) {
				ImGui::SetClipboardText(addr_str);
			}
			ImGui::PopID();

			ImGui::TableNextColumn();
			UIHelpers::ClickableAddress(lb->base);

			ImGui::TableNextColumn();
			ImGui::TextUnformatted(lb->description.c_str());
		}
		ImGui::EndTable();
	}
}
