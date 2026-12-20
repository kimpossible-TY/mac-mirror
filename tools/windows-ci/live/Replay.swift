// Benchmark only. Replay numerical labels from a distinct, completed desktop
// run. This process never opens Application Support or the user's backup.
import Foundation
import CryptoKit

@main struct Replay {
    struct Input: Decodable {
        let switches: [Int]
        let wheels: [[Int]]
    }
    struct Prior: Encodable {
        let next: Int
        let gain: Int
    }

    static func main() throws {
        let input = try JSONDecoder().decode(Input.self, from: FileHandle.standardInput.readDataToEndOfFile())
        let key = SymmetricKey(size: .bits256)
        var predictor = Personalization()
        for app in input.switches {
            precondition((0...1).contains(app))
            _ = predictor.focus(bundle: "test.\(app)", context: app+1, key: key)
        }
        for w in input.wheels {
            let e = LearningEvent(app: LearningStore.token("test.\(w[0])",key),
                                  source: 0, units: w[1], displacement: w[2], latency: w[3])
            guard e.valid else { throw LearningProblem("Invalid prior measurement") }
            predictor.learn(e)
        }
        let priors = try [0,1].map { app -> Prior in
            var reader = predictor
            reader.disconnect()
            _ = reader.focus(bundle: "test.\(1-app)", context: 2-app, key: key)
            _ = reader.focus(bundle: "test.\(app)", context: 1+app, key: key)
            let hints = reader.hints
            guard hints.target > 0, hints.stepGain > 0 else { throw LearningProblem("Not enough prior evidence") }
            return Prior(next: hints.target-1, gain: hints.stepGain)
        }
        FileHandle.standardOutput.write(try JSONEncoder().encode(priors))
    }
}
