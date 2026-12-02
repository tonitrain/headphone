"""LAN speech recognition for the ESP32 headset microphone."""

import argparse
import io
import wave

from fastapi import FastAPI, HTTPException, Request
from faster_whisper import WhisperModel
from starlette.concurrency import run_in_threadpool
from starlette.requests import ClientDisconnect
import uvicorn


def transcribe(model, pcm, rate):
    # faster-whisper's audio decoder resamples from the WAV rate to 16 kHz.
    audio = io.BytesIO()
    with wave.open(audio, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(rate)
        wav.writeframes(pcm)
    audio.seek(0)
    segments, _ = model.transcribe(
        audio, language="zh", vad_filter=True, initial_prompt="以下是普通话的简体中文转写。"
    )
    return "".join(segment.text for segment in segments).strip()


def create_app(model):
    app = FastAPI()

    @app.post("/asr")
    async def recognize(request: Request):
        rate_header = request.headers.get("x-sample-rate")
        if rate_header not in ("8000", "16000"):
            raise HTTPException(400, "X-Sample-Rate must be 8000 or 16000")
        if request.headers.get("content-type", "").split(";")[0] != "application/octet-stream":
            raise HTTPException(415, "Expected mono signed 16-bit little-endian PCM")
        rate = int(rate_header)
        pcm = bytearray()
        try:
            async for chunk in request.stream():
                if len(pcm) + len(chunk) > 30 * rate * 2:
                    raise HTTPException(413, "Maximum recording length is 30 seconds")
                pcm.extend(chunk)
        except ClientDisconnect:
            raise HTTPException(400, "Incomplete upload")
        if not pcm or len(pcm) % 2:
            raise HTTPException(400, "Expected complete 16-bit samples")
        text = await run_in_threadpool(transcribe, model, pcm, rate)
        return {"text": text}

    return app


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", default="base", help="Multilingual model name or local model directory")
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=8001)
    args = parser.parse_args()
    model = WhisperModel(args.model, device="cpu", compute_type="int8")
    uvicorn.run(create_app(model), host=args.host, port=args.port)
