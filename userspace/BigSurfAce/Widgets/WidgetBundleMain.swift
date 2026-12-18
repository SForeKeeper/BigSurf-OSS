// SPDX-License-Identifier: BSD-3-Clause
// Entry point for BigSurfAceWidgets.appex (#1053). Separated from SurfaceWidgets.swift
// so host AddressSanitizer tests compile the widget views, providers, and AppIntents
// with their own test runner entry point.
import SwiftUI
import WidgetKit

@main
struct BigSurfAceWidgetBundle: WidgetBundle {
    var body: some Widget {
        SurfacePowerWidget()
        SurfaceComputeWidget()
        SurfaceThermalStandbyWidget()
        SurfaceQuickControlsWidget()
    }
}
