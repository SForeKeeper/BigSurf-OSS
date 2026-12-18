import Foundation

enum SpeakerTune {
    static let wave: Data = makeWave()

    private static func makeWave() -> Data {
        let rate = 48_000
        let channels = 2
        let amplitude = 3_276.0 // Peak is at most -20 dBFS in signed 16-bit PCM.
        let ramp = rate / 40
        let beat = rate * 3 / 10
        let gap = rate / 40
        // First phrase of Ode to Joy. Durations are in quarter-beats.
        let notes = [(64, 4), (64, 4), (65, 4), (67, 4), (67, 4), (65, 4), (64, 4), (62, 4),
                     (60, 4), (60, 4), (62, 4), (64, 4), (64, 6), (62, 2), (62, 8)]
        let frameCount = notes.reduce(0) { $0 + beat * $1.1 / 4 }
        let pcmBytes = frameCount * channels * MemoryLayout<Int16>.size
        var wave = Data(capacity: 44 + pcmBytes)

        func fourCC(_ text: String) { wave.append(contentsOf: text.utf8) }
        func word<T: FixedWidthInteger>(_ value: T) {
            var littleEndian = value.littleEndian
            withUnsafeBytes(of: &littleEndian) { wave.append(contentsOf: $0) }
        }

        fourCC("RIFF")
        word(UInt32(pcmBytes + 36))
        fourCC("WAVE")
        fourCC("fmt ")
        word(UInt32(16))
        word(UInt16(1))
        word(UInt16(channels))
        word(UInt32(rate))
        word(UInt32(rate * channels * 2))
        word(UInt16(channels * 2))
        word(UInt16(16))
        fourCC("data")
        word(UInt32(pcmBytes))

        for (note, quarters) in notes {
            let count = beat * quarters / 4
            let sounding = count - gap
            let phaseStep = 2 * Double.pi * 440 * pow(2, Double(note - 69) / 12) / Double(rate)
            for frame in 0..<count {
                let edge = max(0, min(frame, sounding - 1 - frame))
                let envelope = edge >= ramp ? 1 : (1 - cos(.pi * Double(edge) / Double(ramp))) / 2
                let sample = Int16((amplitude * envelope * sin(phaseStep * Double(frame))).rounded())
                for _ in 0..<channels { word(sample) }
            }
        }
        return wave
    }
}
