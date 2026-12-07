SuperStrict

Framework BRL.StandardIO
Import BRL.EndianStream
Import BRL.FileSystem
Import BRL.IO
Import BRL.Threads
Import Audio.SoloudAudio
Import Audio.SoloudMiniAudio
Import Audio.WavStream
Import "manual_mixer.cpp"

Extern
	Function bmx_test_manual_mixer(engine:Byte Ptr)
End Extern

Type TManualSoloudDriver Extends TSoloudAudioDriver
	Method Name:String()
		Return "Buffered streaming test"
	End Method

	Method Backend:Int()
		Return SOLOUD_NULLDRIVER
	End Method

	Method Startup:Int()
		If Not Super.Startup() Then Return False
		bmx_test_manual_mixer(_soloud.slPtr)
		Return True
	End Method
End Type

Function Check(condition:Int, message:String)
	If Not condition Then Throw message
End Function

Function WriteWave(path:String, sample:Int, frames:Int = 4093)
	Local wav:TStream = WriteStream(path)
	Check(wav <> Null, "open WAV fixture")
	wav = LittleEndianStream(wav)
	wav.WriteString("RIFF")
	wav.WriteInt(36 + frames * 2)
	wav.WriteString("WAVEfmt ")
	wav.WriteInt(16)
	wav.WriteShort(1)
	wav.WriteShort(1)
	wav.WriteInt(44100)
	wav.WriteInt(88200)
	wav.WriteShort(2)
	wav.WriteShort(16)
	wav.WriteString("data")
	wav.WriteInt(frames * 2)
	For Local frame:Int = 0 Until frames
		wav.WriteShort(sample)
	Next
	wav.Close()
End Function

Local base:String = AppDir + "/buffered-stream-base"
Local overlay:String = AppDir + "/buffered-stream-overlay"
CreateDir(base)
CreateDir(overlay)
WriteWave(base + "/music.wav", -10000)
WriteWave(overlay + "/music.wav", 10000)
WriteWave(overlay + "/long.wav", 10000, 100000)

MaxIO.Init()
Check(MaxIO.Mount(base, "/", True), "mount base assets")
Check(MaxIO.Mount(overlay, "/", False), "mount override assets first")
Local driver:TManualSoloudDriver = New TManualSoloudDriver
SetAudioDriver(driver.Name())
Check(GetAudioDriver() = driver, "select test SoLoud driver")

Local sound:TSound = LoadSound("music.wav", SOUND_STREAM | SOUND_LOOP)
Check(sound And TSLWavStream(TSoloudSound(sound)._sound), "SOUND_STREAM selected buffered WavStream")
Local channel:TSoloudChannel = TSoloudChannel(PlaySound(sound))
Local output:Float[1024]
Local positive:Int
Local negative:Int
For Local block:Int = 0 Until 160
	Soloud_mix(driver._soloud.slPtr, Varptr output[0], 512)
	For Local sample:Float = EachIn output
		If sample > 0.1 Then positive :+ 1
		If sample < -0.1 Then negative :+ 1
	Next
	If channel.LoopCount() >= 2 Then Exit
	Delay 3
Next
Check(positive > 8192 And negative = 0, "the mixer plays the MaxIO override across loop boundaries")
Check(channel.LoopCount() >= 2 And channel.Playing(), "looped sound is still playing")
channel.Stop()

Local oneshot:TSound = LoadSound("music.wav", SOUND_STREAM)
Local once:TSoloudChannel = TSoloudChannel(PlaySound(oneshot))
For Local block:Int = 0 Until 160
	Soloud_mix(driver._soloud.slPtr, Varptr output[0], 512)
	If Not once.Playing() Then Exit
	Delay 3
Next
Check(Not once.Playing() And once.LoopCount() = 0, "one-shot stream drains and stops without looping")

Local stream:TStream = ReadStream("long.wav")
Local observed:TBlockingReadStream = New TBlockingReadStream
observed.SetStream(stream)
Local source:TSLWavStream = New TSLWavStream
Check(source.LoadBufferedStream(observed, True) = SO_NO_ERROR, "load a caller-provided stream")
Local voice:Int = driver._soloud.Play(source)
For Local attempt:Int = 0 Until 200
	If AtomicAdd(observed.inWorkerRead, 0) Then Exit
	Delay 2
Next
Check(AtomicAdd(observed.inWorkerRead, 0), "a registered BlitzMax worker reads the stream")
' Keep the worker blocked until both of these calls return.
Soloud_mix(driver._soloud.slPtr, Varptr output[0], 512)
driver._soloud.Stop(voice)
source.destroy()
AtomicSwap(observed.allowRead, 1)
For Local attempt:Int = 0 Until 200
	If AtomicAdd(observed.closed, 0) Then Exit
	Delay 2
Next
Check(AtomicAdd(observed.closed, 0), "stopping playback lets the worker close its owned stream")

TSoloudSound(sound)._sound.destroy()
TSoloudSound(oneshot)._sound.destroy()
SetAudioDriver("Null")
Local unmounted:Int
For Local attempt:Int = 0 Until 200
	unmounted = MaxIO.Unmount(overlay)
	If unmounted Then Exit
	Delay 2
Next
Check(unmounted, "owned MaxIO streams close after playback stops and sounds are destroyed")
Check(MaxIO.Unmount(base), "base mount has no leaked file handles")
MaxIO.DeInit()
DeleteFile(base + "/music.wav")
DeleteFile(overlay + "/music.wav")
DeleteFile(overlay + "/long.wav")
DeleteDir(base)
DeleteDir(overlay)
Print "SoLoud worker streaming passed"

Type TBlockingReadStream Extends TStreamWrapper
	Field inWorkerRead:Int
	Field allowRead:Int
	Field closed:Int
	Field caller:TThread = CurrentThread()

	Method Read:Long(dst:Byte Ptr, count:Long) Override
		If CurrentThread() = caller Then Return Super.Read(dst, count)
		If Not CurrentThread() Or Not GCThreadIsRegistered() Then Throw "worker must be registered with BlitzMax"
		AtomicSwap(inWorkerRead, 1)
		While Not AtomicAdd(allowRead, 0)
			Delay 1
		Wend
		Local read:Long = Super.Read(dst, count)
		AtomicSwap(inWorkerRead, 0)
		Return read
	End Method
	Method Close() Override
		Super.Close()
		AtomicSwap(closed, 1)
	End Method

End Type
