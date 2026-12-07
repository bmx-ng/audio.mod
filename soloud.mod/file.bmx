' Copyright (c) 2016-2022 Bruce A Henderson
'
' This software is provided 'as-is', without any express or implied
' warranty. In no event will the authors be held liable for any damages
' arising from the use of this software.
'
' Permission is granted to anyone to use this software for any purpose,
' including commercial applications, and to alter it and redistribute it
' freely, subject to the following restrictions:
'
'    1. The origin of this software must not be misrepresented; you must not
'    claim that you wrote the original software. If you use this software
'    in a product, an acknowledgment in the product documentation would be
'    appreciated but is not required.
'
'    2. Altered source versions must be plainly marked as such, and must not be
'    misrepresented as being the original software.
'
'    3. This notice may not be removed or altered from any source
'    distribution.
'
SuperStrict

Import BRL.Threads
Import Audio.Streams
Import Audio.WavStream
Import Audio.VorbisStream
Import Audio.FlacStream
Import Audio.Mp3Stream
Import "common.bmx"

Type TStreamFile

	Field filePtr:Byte Ptr
	Field stream:TStream
	Field shouldCloseStream:Int
	
	Method Create:TStreamFile(stream:TStream, shouldCloseStream:Int = True)
		filePtr = bmx_soloud_streamfile_new(Self)
		Self.stream = stream
		stream.Seek(0)
		Return Self
	End Method
	
	Function _eof:Int(sf:TStreamFile) { nomangle }
		Return sf.stream.Eof()
	End Function

	Function _seek(sf:TStreamFile, offset:Int) { nomangle }
		sf.stream.Seek(offset)
	End Function
	
	Function _length:Int(sf:TStreamFile) { nomangle }
		Return sf.stream.Size()
	End Function
	
	Function _pos:Int(sf:TStreamFile) { nomangle }
		Return sf.stream.Pos()
	End Function
	
	Function _read:Int(sf:TStreamFile, dst:Byte Ptr, size:Int) { nomangle }
		Return sf.stream.Read(dst, size)
	End Function

	Function _destroy(sf:TStreamFile) { nomangle }
		If sf.shouldCloseStream And sf.stream Then
			sf.stream.Close()
			sf.stream = Null
		End if
	End Function

	Method Free()
		If filePtr Then
			bmx_soloud_streamfile_free(filePtr)
			filePtr = Null
		End If
	End Method

End Type

' Converts stream failures into short reads at the native decoder boundary.
' A worker exclusively owns access to the stream while a voice is active.
Type TSoloudBufferedInput Extends TStreamWrapper
	Field ownsStream:Int

	Function StartWorker:Int(context:Byte Ptr) { nomangle }
		Local job:TSoloudDecodeJob = New TSoloudDecodeJob
		job.context = context
		Local worker:TThread = CreateThread(TSoloudDecodeJob.Run, job)
		If Not worker Then Return False
		worker.Detach()
		Return True
	End Function

	Method Read:Long(dst:Byte Ptr, count:Long) Override
		Try
			Return Max(0:Long, Super.Read(dst, count))
		Catch failure:Object
			Return 0
		End Try
	End Method

	Method Seek:Long(position:Long, whence:Int = SEEK_SET_) Override
		Try
			Return Super.Seek(position, whence)
		Catch failure:Object
			Return -1
		End Try
	End Method

	Method Pos:Long() Override
		Try
			Return Super.Pos()
		Catch failure:Object
			Return -1
		End Try
	End Method

	Method Close() Override
		If ownsStream Then
			Try
				Super.Close()
			Catch failure:Object
				' A stream can fail while closing. Keep that exception on the worker.
			End Try
		End If
	End Method
End Type

Private

' A decoder borrows this cursor for the lifetime of its native worker.
Type TSoloudDecoderCursor Extends TStream
	Field handle:Byte Ptr

	Method Size:Long() Override
		Return bmx_soloud_decoder_cursor_size(handle)
	End Method

	Method Pos:Long() Override
		Return bmx_soloud_decoder_cursor_pos(handle)
	End Method

	Method Eof:Int() Override
		Return Pos() = Size()
	End Method

	Method Seek:Long(position:Long, whence:Int = SEEK_SET_) Override
		Local origin:Long
		Select whence
			Case SEEK_END_ origin = Size()
			Case SEEK_CUR_ origin = Pos()
		End Select
		If position < -origin Or position > Size() - origin Then Return -1
		Local target:Long = origin + position
		bmx_soloud_decoder_cursor_seek(handle, Int(target))
		Return target
	End Method

	Method Read:Long(destination:Byte Ptr, count:Long) Override
		If count < 0 Then Return -1
		Return bmx_soloud_decoder_cursor_read(handle, destination, Int(Min(count, Size() - Pos())))
	End Method
End Type

Type TSoloudDecoderSession
	Field decoder:TAudioStreamDecoder
	Field samples:Float[]

	Function Open:TSoloudDecoderSession(cursor:Byte Ptr, channels:Int Var, hertz:Int Var, frames:Long Var) { nomangle }
		Local stream:TSoloudDecoderCursor = New TSoloudDecoderCursor
		stream.handle = cursor
		Try
			Local source:TAudioStreamDecoder = OpenAudioStreamDecoder(stream)
			If Not source Then Return Null
			Local session:TSoloudDecoderSession = New TSoloudDecoderSession
			session.decoder = source
			channels = source.channels
			hertz = source.hertz
			frames = source.frames
			Return session
		Catch failure:Object
			Return Null
		End Try
	End Function

	Function Read:Int(session:TSoloudDecoderSession, destination:Float Ptr, count:Int) { nomangle }
		Local channels:Int = session.decoder.channels
		Try
			If session.samples.length < count * channels Then session.samples = New Float[count * channels]
			Local frames:Int = session.decoder.ReadFrames(session.samples, count)
			If frames < 0 Or frames > count Then Return -1
			If frames Then MemCopy(destination, Varptr session.samples[0], Size_T(frames * channels) * 4)
			Return frames
		Catch failure:Object
			Return -1
		End Try
	End Function

	Function Seek:Int(session:TSoloudDecoderSession, frame:Long) { nomangle }
		Try
			Return session.decoder.SeekFrame(frame)
		Catch failure:Object
			Return False
		End Try
	End Function

	Function Close(session:TSoloudDecoderSession) { nomangle }
		Try
			session.decoder.Close()
		Catch failure:Object
			' The asynchronous decoder cannot report a close error to the caller.
		End Try
		session.decoder = Null
	End Function
End Type


Type TSoloudDecodeJob
	Field context:Byte Ptr

	Function Run:Object(value:Object)
		Local job:TSoloudDecodeJob = TSoloudDecodeJob(value)
		bmx_soloud_decode_stream(job.context)
		Return Null
	End Function
End Type
