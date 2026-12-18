// SPDX-License-Identifier: BSD-3-Clause
// Customize toolbar, per-tile resize/reorder/remove chrome, and searchable
// categorized `TileGallerySheet` for BigSurf Ace's Quick Panel and Hardware Cockpit.
// Avoids SwiftUIMacros (`#Preview`, `@Entry`) so CLT `swiftc -warnings-as-errors` builds cleanly.
import SwiftUI

/// Customize bar revealed below the panel header when Customize mode is active:
/// curated presets, 1-click material switcher (`Liquid` / `Clear` / `Frosted`),
/// menu-bar live telemetry pill switches, and "+ Add Tile…".
struct CustomizeToolbarDeck: View {
    let model: AppModel
    let openGallery: () -> Void
    let onSelectPreset: (TilePreset) -> Void
    @Environment(\.colorScheme) private var scheme

    private func togglePill(_ mutate: (inout MenuBarPillConfig) -> Void) {
        var next = model.tileLayout.pills
        mutate(&next)
        model.tileLayout.setPills(next)
    }

    var body: some View {
        let layout = model.tileLayout
        let pills = layout.pills

        VStack(alignment: .leading, spacing: 8) {
            HStack(spacing: 6) {
                Text("PRESETS")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 6) {
                        ForEach(TilePreset.allCases, id: \.self) { preset in
                            let active = layout.activePreset == preset
                            Button {
                                onSelectPreset(preset)
                            } label: {
                                HStack(spacing: 4) {
                                    Image(systemName: preset.symbol)
                                        .font(.system(size: 10.5, weight: .semibold))
                                    Text(preset.title)
                                        .font(.system(size: 11, weight: .semibold))
                                }
                                .foregroundStyle(active ? .white : .primary.opacity(0.85))
                                .padding(.horizontal, 9)
                                .frame(height: 26)
                                .background(
                                    Capsule().fill(active ? AnyShapeStyle(QuickStyle.fill) : AnyShapeStyle(QuickStyle.well(scheme)))
                                )
                            }
                            .buttonStyle(QuickPressStyle(scale: 0.95))
                            .focusEffectDisabled()
                        }
                    }
                }
                Spacer(minLength: 4)
                Button(action: openGallery) {
                    HStack(spacing: 4) {
                        Image(systemName: "plus.circle.fill")
                            .font(.system(size: 12, weight: .semibold))
                        Text("Add Tile…")
                            .font(.system(size: 11.5, weight: .semibold))
                    }
                    .foregroundStyle(.white)
                    .padding(.horizontal, 11)
                    .frame(height: 28)
                    .background(Capsule().fill(QuickStyle.fill))
                }
                .buttonStyle(QuickPressStyle(scale: 0.95))
                .focusEffectDisabled()
                .accessibilityLabel("Add Tile")
            }

            HStack(spacing: 6) {
                Text("MATERIAL")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                MaterialStyleSwitcherPill(model: model, compactLabels: false)
                Spacer(minLength: 0)
            }

            HStack(spacing: 6) {
                Text("MENU PILLS")
                    .font(.system(size: 9.5, weight: .bold))
                    .tracking(0.4)
                    .foregroundStyle(.secondary)
                ScrollView(.horizontal, showsIndicators: false) {
                    HStack(spacing: 6) {
                        PillToggleChip(title: "Power W", symbol: "bolt.fill", active: pills.showPower) {
                            togglePill { $0.showPower.toggle() }
                        }
                        PillToggleChip(title: "CPU/GPU", symbol: "cpu", active: pills.showCpuGpu) {
                            togglePill { $0.showCpuGpu.toggle() }
                        }
                        PillToggleChip(title: "Temp °C", symbol: "thermometer.medium", active: pills.showTemp) {
                            togglePill { $0.showTemp.toggle() }
                        }
                        PillToggleChip(title: "Flip Hz", symbol: "sparkles.tv", active: pills.showFps) {
                            togglePill { $0.showFps.toggle() }
                        }
                    }
                    .padding(.trailing, 4)
                }
                Spacer(minLength: 0)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 9)
        .quickTileGlass(id: "deck.customize", radius: 16, interactive: false)
    }
}

private struct PillToggleChip: View {
    let title: String
    let symbol: String
    let active: Bool
    let action: () -> Void
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: symbol)
                    .font(.system(size: 10, weight: .semibold))
                Text(title)
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
            }
            .foregroundStyle(active ? .white : .primary.opacity(0.8))
            .padding(.horizontal, 8)
            .frame(height: 24)
            .background(
                Capsule().fill(active ? AnyShapeStyle(QuickStyle.fill) : AnyShapeStyle(QuickStyle.well(scheme)))
            )
        }
        .buttonStyle(QuickPressStyle(scale: 0.95))
        .focusEffectDisabled()
    }
}

/// Overlay controls shown on each tile while Customize mode is active:
/// remove (`-`), size cycle (`1×1` / `2×1` / `2×2` / `4×2`), `←`/`→` move, and drag-and-drop reorder.
struct CustomizableTileContainer<Content: View>: View {
    let model: AppModel
    let tile: PlacedTile
    let index: Int
    let totalCount: Int
    @ViewBuilder let content: () -> Content
    @State private var isDropTargeted = false
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let customizing = model.tileLayout.isCustomizing
        let def = TileCatalog.definition(for: tile.id)
        let canResize = (def?.supportedSizes.count ?? 1) > 1

        ZStack {
            // Scale the inner tile slightly inward toward the bottom while customizing so the
            // top-leading `-` button and top-trailing size capsule clear tile titles and header badges.
            content()
                .allowsHitTesting(!customizing)
                .scaleEffect(customizing ? 0.88 : 1.0, anchor: UnitPoint(x: 0.5, y: 0.85))
                .opacity(customizing ? 0.88 : 1.0)
                .animation(QuickStyle.spring, value: customizing)

            if customizing {
                RoundedRectangle(cornerRadius: 22, style: .continuous)
                    .strokeBorder(
                        isDropTargeted ? Color.accentColor : Color.accentColor.opacity(0.55),
                        style: StrokeStyle(lineWidth: isDropTargeted ? 2.2 : 1.3, dash: isDropTargeted ? [] : [5, 4])
                    )

                VStack {
                    HStack(spacing: 6) {
                        Button {
                            withAnimation(QuickStyle.spring) {
                                model.tileLayout.removeTile(tile.id)
                            }
                        } label: {
                            Image(systemName: "minus.circle.fill")
                                .font(.system(size: 17, weight: .bold))
                                .symbolRenderingMode(.palette)
                                .foregroundStyle(.white, Color.red)
                                .shadow(color: .black.opacity(0.25), radius: 2, y: 1)
                        }
                        .buttonStyle(QuickPressStyle(scale: 0.9))
                        .focusEffectDisabled()
                        .disabled(totalCount <= 1)
                        .opacity(totalCount > 1 ? 1 : 0.35)
                        .help("Remove tile")
                        .accessibilityLabel("Remove \(def?.title ?? tile.id)")

                        Spacer(minLength: 4)

                        Button {
                            guard canResize else { return }
                            withAnimation(QuickStyle.spring) {
                                model.tileLayout.cycleSize(tile.id)
                            }
                        } label: {
                            HStack(spacing: 3) {
                                Text(tile.size.badge)
                                    .font(.system(size: 10.5, weight: .bold))
                                    .monospacedDigit()
                                if canResize {
                                    Image(systemName: "arrow.up.left.and.arrow.down.right")
                                        .font(.system(size: 8.5, weight: .bold))
                                }
                            }
                            .foregroundStyle(.white)
                            .padding(.horizontal, 7)
                            .frame(height: 22)
                            .background(
                                Capsule().fill(canResize ? Color.accentColor : Color.secondary.opacity(0.65))
                                    .shadow(color: .black.opacity(0.22), radius: 2, y: 1)
                            )
                        }
                        .buttonStyle(QuickPressStyle(scale: 0.92))
                        .focusEffectDisabled()
                        .disabled(!canResize)
                        .help(canResize ? "Cycle tile size" : "Fixed tile size")
                        .accessibilityLabel("Size \(tile.size.badge)")
                    }

                    Spacer(minLength: 4)

                    HStack(spacing: 4) {
                        Spacer()
                        HStack(spacing: 2) {
                            Button {
                                withAnimation(QuickStyle.spring) {
                                    model.tileLayout.moveTile(tile.id, by: -1)
                                }
                            } label: {
                                Image(systemName: "chevron.left")
                                    .font(.system(size: 10, weight: .bold))
                                    .frame(width: 24, height: 22)
                            }
                            .buttonStyle(.plain)
                            .focusEffectDisabled()
                            .disabled(index == 0)
                            .opacity(index > 0 ? 1 : 0.35)
                            .accessibilityLabel("Move earlier")

                            Divider().frame(height: 12)

                            Button {
                                withAnimation(QuickStyle.spring) {
                                    model.tileLayout.moveTile(tile.id, by: 1)
                                }
                            } label: {
                                Image(systemName: "chevron.right")
                                    .font(.system(size: 10, weight: .bold))
                                    .frame(width: 24, height: 22)
                            }
                            .buttonStyle(.plain)
                            .focusEffectDisabled()
                            .disabled(index >= totalCount - 1)
                            .opacity(index < totalCount - 1 ? 1 : 0.35)
                            .accessibilityLabel("Move later")
                        }
                        .background(
                            Capsule()
                                .fill(scheme == .dark ? Color.black.opacity(0.68) : Color.white.opacity(0.92))
                                .shadow(color: .black.opacity(0.18), radius: 2, y: 1)
                        )
                    }
                }
                .padding(6)
            }
        }
        .draggable(tile.id)
        .dropDestination(for: String.self) { items, _ in
            guard customizing, let sourceID = items.first, sourceID != tile.id else { return false }
            withAnimation(QuickStyle.spring) {
                model.tileLayout.reorderTile(movingID: sourceID, targetID: tile.id)
            }
            return true
        } isTargeted: { targeted in
            if customizing {
                isDropTargeted = targeted
            }
        }
    }
}

/// Searchable, categorized tile gallery presented inline over the Quick Panel or Cockpit
/// so clicking inside never triggers outside-window dismissal on `QuickFloatingPanel`.
struct TileGallerySheet: View {
    let model: AppModel
    let close: () -> Void
    @State private var query = ""
    @State private var selectedCategory: TileCategory? = nil
    @Environment(\.colorScheme) private var scheme
    @Environment(\.quickPicture) private var picture

    private var filteredSections: [(category: TileCategory, items: [TileDefinition])] {
        let categories = selectedCategory.map { [$0] } ?? TileCategory.allCases
        return categories.compactMap { cat in
            let matches = TileCatalog.search(query, category: cat)
            return matches.isEmpty ? nil : (cat, matches)
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 8) {
                Image(systemName: "square.grid.3x2.fill")
                    .font(.system(size: 14, weight: .bold))
                    .foregroundStyle(Color.accentColor)
                VStack(alignment: .leading, spacing: 0) {
                    Text("Tile & Instrument Gallery")
                        .font(.system(size: 14, weight: .bold))
                    Text("\(TileCatalog.all.count) hardware controls, telemetry graphs & launchers")
                        .font(.system(size: 10.5))
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button(action: close) {
                    Text("Done")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 12)
                        .frame(height: 28)
                        .background(Capsule().fill(QuickStyle.fill))
                }
                .buttonStyle(QuickPressStyle(scale: 0.95))
                .focusEffectDisabled()
            }

            HStack(spacing: 8) {
                Image(systemName: "magnifyingglass")
                    .font(.system(size: 12, weight: .semibold))
                    .foregroundStyle(.secondary)
                if picture {
                    Text("Search controls, RAPL, PC10, Xe2, VRR, Wi-Fi 7…")
                        .font(.system(size: 12))
                        .foregroundStyle(.tertiary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                } else {
                    TextField("Search controls, RAPL, PC10, Xe2, VRR, Wi-Fi 7…", text: $query)
                        .textFieldStyle(.plain)
                        .font(.system(size: 12.5))
                }
                if !query.isEmpty {
                    Button { query = "" } label: {
                        Image(systemName: "xmark.circle.fill")
                            .font(.system(size: 12))
                            .foregroundStyle(.secondary)
                    }
                    .buttonStyle(.plain)
                }
            }
            .padding(.horizontal, 10)
            .frame(height: 32)
            .background(RoundedRectangle(cornerRadius: 10, style: .continuous).fill(QuickStyle.well(scheme)))

            ScrollView(.horizontal, showsIndicators: false) {
                HStack(spacing: 6) {
                    GalleryCategoryChip(title: "All", symbol: "square.grid.2x2", chosen: selectedCategory == nil) {
                        selectedCategory = nil
                    }
                    ForEach(TileCategory.allCases, id: \.self) { category in
                        GalleryCategoryChip(
                            title: category.title,
                            symbol: category.symbol,
                            chosen: selectedCategory == category
                        ) {
                            selectedCategory = (selectedCategory == category) ? nil : category
                        }
                    }
                }
                .padding(.trailing, 10)
            }

            ScrollView(.vertical, showsIndicators: true) {
                VStack(alignment: .leading, spacing: 12) {
                    if filteredSections.isEmpty {
                        Text("No tiles match “\(query)”.")
                            .font(.system(size: 12))
                            .foregroundStyle(.secondary)
                            .frame(maxWidth: .infinity, alignment: .center)
                            .padding(.vertical, 24)
                    }
                    ForEach(filteredSections, id: \.category) { section in
                        VStack(alignment: .leading, spacing: 6) {
                            HStack(spacing: 5) {
                                Image(systemName: section.category.symbol)
                                    .font(.system(size: 10.5, weight: .bold))
                                Text(section.category.title.uppercased())
                                    .font(.system(size: 10, weight: .bold))
                                    .tracking(0.4)
                            }
                            .foregroundStyle(.secondary)

                            ForEach(section.items) { item in
                                GalleryTileRow(model: model, definition: item)
                            }
                        }
                    }
                }
                .padding(.trailing, 2)
            }
            .frame(minHeight: 220, maxHeight: 420)
        }
        .padding(14)
        .background {
            if model.tileLayout.materialStyle.usesLiquidGlass {
                RoundedRectangle(cornerRadius: 20, style: .continuous)
                    .fill(scheme == .dark ? Color.black.opacity(0.44) : Color.white.opacity(0.42))
            } else {
                RoundedRectangle(cornerRadius: 20, style: .continuous)
                    .fill(scheme == .dark ? Color(red: 0.13, green: 0.14, blue: 0.17).opacity(0.98)
                                          : Color(red: 0.96, green: 0.96, blue: 0.98).opacity(0.98))
                    .overlay(
                        RoundedRectangle(cornerRadius: 20, style: .continuous)
                            .strokeBorder(QuickStyle.rim(scheme), lineWidth: 0.8)
                    )
                    .shadow(color: .black.opacity(0.32), radius: 14, y: 5)
            }
        }
        .quickTileGlass(id: "sheet.tile-gallery", radius: 20, interactive: false)
    }
}

private struct GalleryCategoryChip: View {
    let title: String
    let symbol: String
    let chosen: Bool
    let action: () -> Void
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: symbol)
                    .font(.system(size: 9.5, weight: .semibold))
                Text(title)
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
            }
            .fixedSize(horizontal: true, vertical: false)
            .foregroundStyle(chosen ? .white : .primary.opacity(0.85))
            .padding(.horizontal, 8)
            .frame(height: 26)
            .background(
                Capsule().fill(chosen ? AnyShapeStyle(QuickStyle.fill) : AnyShapeStyle(QuickStyle.well(scheme)))
            )
        }
        .buttonStyle(QuickPressStyle(scale: 0.95))
        .focusEffectDisabled()
    }
}

private struct GalleryTileRow: View {
    let model: AppModel
    let definition: TileDefinition
    @Environment(\.colorScheme) private var scheme

    var body: some View {
        let added = model.tileLayout.contains(definition.id)

        HStack(spacing: 10) {
            ZStack {
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .fill(added ? AnyShapeStyle(QuickStyle.fill) : AnyShapeStyle(QuickStyle.well(scheme)))
                Image(systemName: definition.symbol)
                    .font(.system(size: 14, weight: .semibold))
                    .foregroundStyle(added ? .white : .primary.opacity(0.8))
            }
            .frame(width: 34, height: 34)

            VStack(alignment: .leading, spacing: 2) {
                HStack(spacing: 5) {
                    Text(definition.title)
                        .font(.system(size: 12, weight: .semibold))
                        .lineLimit(1)
                    HStack(spacing: 3) {
                        ForEach(definition.supportedSizes, id: \.self) { sz in
                            Text(sz.badge)
                                .font(.system(size: 9, weight: .bold))
                                .monospacedDigit()
                                .foregroundStyle(.secondary)
                                .padding(.horizontal, 4)
                                .padding(.vertical, 1)
                                .background(Capsule().fill(QuickStyle.well(scheme)))
                        }
                    }
                }
                Text(definition.subtitle)
                    .font(.system(size: 10.5))
                    .foregroundStyle(.secondary)
                    .lineLimit(2)
            }

            Spacer(minLength: 6)

            Button {
                withAnimation(QuickStyle.spring) {
                    if added {
                        model.tileLayout.removeTile(definition.id)
                    } else {
                        model.tileLayout.addTile(definition.id, size: definition.defaultSize)
                    }
                }
            } label: {
                HStack(spacing: 4) {
                    Image(systemName: added ? "checkmark" : "plus")
                        .font(.system(size: 10, weight: .bold))
                    Text(added ? "Added" : "Add")
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(added ? Color.accentColor : .white)
                .padding(.horizontal, 10)
                .frame(height: 27)
                .background(
                    Capsule().fill(added ? AnyShapeStyle(Color.accentColor.opacity(0.15)) : AnyShapeStyle(QuickStyle.fill))
                )
            }
            .buttonStyle(QuickPressStyle(scale: 0.95))
            .disabled(added && model.tileLayout.tiles.count <= 1)
        }
        .padding(.horizontal, 10)
        .padding(.vertical, 7)
        .background(QuickModuleGround(radius: 13))
    }
}
