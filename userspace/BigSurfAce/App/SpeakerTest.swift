import AVFoundation
import SwiftUI

struct SpeakerTestSection: View {
    @StateObject private var test = SpeakerTest()

    var body: some View {
        Section {
            HStack {
                Button("PLAY TUNE") { test.play() }.disabled(test.playing)
                Button("Stop") { test.stop() }.disabled(!test.playing)
            }
            .buttonStyle(.bordered)
            Text(test.status).foregroundStyle(.secondary)
        }
        .onDisappear { test.stop() }
    }
}

@MainActor
private final class SpeakerTest: NSObject, ObservableObject, AVAudioPlayerDelegate {
    @Published private(set) var playing = false
    @Published private(set) var status = "Uses the output selected in Sound settings."
    private var player: AVAudioPlayer?

    func play() {
        guard !playing else { return }
        do {
            let player = try AVAudioPlayer(data: SpeakerTune.wave, fileTypeHint: AVFileType.wav.rawValue)
            player.delegate = self
            player.volume = 1
            guard player.play() else {
                status = "Could not start playback."
                return
            }
            self.player = player
            playing = true
            status = "Playing…"
        } catch {
            status = "Could not start playback: " + error.localizedDescription
        }
    }

    func stop() {
        guard let player else { return }
        player.stop()
        self.player = nil
        playing = false
        status = "Playback stopped."
    }

    nonisolated func audioPlayerDidFinishPlaying(_ player: AVAudioPlayer, successfully success: Bool) {
        Task { @MainActor [weak self] in
            guard let self, self.player === player else { return }
            self.player = nil
            self.playing = false
            self.status = success ? "Playback finished." : "Playback failed."
        }
    }

    nonisolated func audioPlayerDecodeErrorDidOccur(_ player: AVAudioPlayer, error: Error?) {
        audioPlayerDidFinishPlaying(player, successfully: false)
    }
}
