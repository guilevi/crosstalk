// Speech rendered to audio rather than played, for the SAPI voice in bottles:
// the Windows program receives the samples and decides what to do with them.
//
// After RENDER's "OK <sample rate>" line come chunks of 16-bit mono PCM, each
// a little-endian UInt32 byte count and that many bytes. A count of 0 ends the
// audio; 0xFFFFFFFF ends it as failed. A client cancels by disconnecting.
//
// Every render has a synthesizer of its own, so renders wait neither for each
// other nor for the screen-reader queue in Speaker.swift, and nothing that
// interrupts or stops one touches the rest.

import AVFoundation
import Foundation

final class Renderer: @unchecked Sendable {
	static let shared = Renderer()

	/// SAPI's usual format; matching what programs ask for spares Wine resampling.
	static let sampleRate = 22050.0
	private static let format = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: sampleRate,
	                                          channels: 1, interleaved: true)!
	/// How long a voice may stay silent before the render counts as failed.
	private static let stall = 10.0

	/// How the SAPI voice sounds, apart from the screen-reader voice.
	let voice = VoiceSettings(prefix: "sapi.")

	/// Plays the Settings test, apart from the screen-reader queue like the rest.
	private lazy var tester = AVSpeechSynthesizer()

	/// Speaks text aloud in the SAPI voice, cutting off an earlier test. Main queue.
	func test(_ text: String) {
		tester.stopSpeaking(at: .immediate)
		tester.speak(voice.utterance(text))
	}

	/// One render's audio on its way from the synthesizer to the client.
	private final class Job: NSObject, AVSpeechSynthesizerDelegate {
		private let cond = NSCondition()
		private var chunks: [Data] = []
		private var ended = false
		private var failed = false
		private var converter: AVAudioConverter?
		private let gain: Float

		init(gain: Float) { self.gain = gain }

		func push(_ d: Data) {
			guard !d.isEmpty else { return }
			cond.lock(); chunks.append(d); cond.signal(); cond.unlock()
		}

		func finish(failed f: Bool = false) {
			cond.lock()
			if !ended { ended = true; failed = f }
			cond.signal(); cond.unlock()
		}

		/// The next chunk, or nil at the end; throws when the render failed.
		func next() throws -> Data? {
			cond.lock(); defer { cond.unlock() }
			let deadline = Date().addingTimeInterval(Renderer.stall)
			while chunks.isEmpty && !ended {
				if !cond.wait(until: deadline) { throw CocoaError(.featureUnsupported) }
			}
			if !chunks.isEmpty { return chunks.removeFirst() }
			if failed { throw CocoaError(.featureUnsupported) }
			return nil
		}

		func receive(_ buffer: AVAudioBuffer) {
			guard let pcm = buffer as? AVAudioPCMBuffer else { return finish(failed: true) }
			// An empty buffer marks the end.
			guard pcm.frameLength > 0 else {
				push(convert(nil))
				return finish()
			}
			if converter == nil || converter!.inputFormat != pcm.format {
				push(convert(nil))
				converter = AVAudioConverter(from: pcm.format, to: Renderer.format)
				if converter == nil { return finish(failed: true) }
			}
			push(convert(pcm))
		}

		/// Converts one buffer, or with nil drains what the converter still holds.
		private func convert(_ input: AVAudioPCMBuffer?) -> Data {
			guard let c = converter else { return Data() }
			var out = Data()
			var pending = input
			while true {
				guard let buf = AVAudioPCMBuffer(pcmFormat: Renderer.format, frameCapacity: 8192) else { break }
				let status = c.convert(to: buf, error: nil) { _, state in
					if let p = pending { pending = nil; state.pointee = .haveData; return p }
					state.pointee = input == nil ? .endOfStream : .noDataNow
					return nil
				}
				let n = Int(buf.frameLength)
				if n > 0, let s = buf.int16ChannelData?[0] {
					if gain < 1 { for i in 0..<n { s[i] = Int16(Float(s[i]) * gain) } }
					out.append(Data(bytes: s, count: n * 2))
				}
				if status != .haveData || n == 0 { break }
			}
			return out
		}

		func speechSynthesizer(_ s: AVSpeechSynthesizer, didFinish u: AVSpeechUtterance) {
			// Backstop for voices that never send the empty buffer.
			DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { self.finish() }
		}

		func speechSynthesizer(_ s: AVSpeechSynthesizer, didCancel u: AVSpeechUtterance) { finish(failed: true) }
	}

	/// Renders text and streams it to a client. Returns false if the client
	/// went away, which cancels the render.
	func render(_ text: String, rate: Float, pitch: Float, to fd: Int32) -> Bool {
		func send(_ count: UInt32, _ body: Data = Data()) -> Bool {
			var data = withUnsafeBytes(of: count.littleEndian) { Data($0) }
			data.append(body)
			return data.withUnsafeBytes { p in
				var off = 0
				while off < p.count {
					let n = write(fd, p.baseAddress! + off, p.count - off)
					if n <= 0 { return false }
					off += n
				}
				return true
			}
		}
		if text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty { return send(0) }

		let (synth, job) = onMain { () -> (AVSpeechSynthesizer, Job) in
			let u = self.voice.utterance(text, rateAdjust: rate, pitchAdjust: pitch)
			// Applied to the samples instead: not every voice honours it here.
			let job = Job(gain: u.volume)
			u.volume = 1
			let synth = AVSpeechSynthesizer()
			synth.delegate = job
			synth.write(u) { job.receive($0) }
			return (synth, job)
		}
		// Keeps the synthesizer alive to the end, and stops it if cut short.
		defer { DispatchQueue.main.async { synth.stopSpeaking(at: .immediate) } }
		do {
			while let chunk = try job.next() {
				if !send(UInt32(chunk.count), chunk) { return false }
			}
			return send(0)
		} catch {
			return send(UInt32.max)
		}
	}
}
