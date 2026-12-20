class mic_monitor_t {
	ui_element;
	standalone;
	context;
	stream;
	source;
	analyzer;
	data;
	timer;
	tooltip;
	label;

	static async get_device_label() {
		try {
			let label = "";
			if ( typeof NativeSpeech == 'undefined' ) {
				let ctx = new AudioContext();
				let stream = await navigator.mediaDevices.getUserMedia({audio:true,video:false,});
				const device_id = stream.getAudioTracks()[0].getSettings().deviceId;
				const l = await navigator.mediaDevices.enumerateDevices();
				l.filter((device)=>( device.kind == 'audioinput' && device.deviceId == device_id )).forEach((device)=>{ label = device.label; });
				stream.getTracks().forEach( track => track.stop() );
				await ctx.close();
			}
			else label = NativeSpeech.getMicName(); // android では mic_monitor_t.get_device_label() は空文字を返す。
			return label;
		}
		catch (e) { console.log('mic_monotor_t.get_device_label() -> '+e); return undefined; }
	}

	static async create(ui_element) {
		const label = await mic_monitor_t.get_device_label();
		return new mic_monitor_t(ui_element,( label !== undefined ? label : '' )); // マイクが見つからなくても不明として作成する。
	}

	constructor(ui_element,label) {
		this.ui_element = ui_element;
		this.label = ( label.length == 0 ? "不明" : label ); // 空の label では tooltip が機能しない。
		this.standalone = false;
		this.timer = 0;
		$(this.ui_element).attr({'data-bs-toggle':'tooltip','data-bs-placement':'top','title':this.label});
		this.tooltip = bootstrap.Tooltip.getOrCreateInstance(this.ui_element,{trigger:( typeof NativeSpeech == 'undefined' ? 'hover' : 'manual' )});
	}

	set_level(pk) { $(this.ui_element).css({'--bs-btn-bg':'rgb(0,'+pk+',0)','background-color':'var(--bs-btn-bg)'}); }

	async start() {
		if (this.standalone) {
			this.context = new AudioContext({sampleRate:16000});
			this.stream = await navigator.mediaDevices.getUserMedia({audio:{echoCancellation:false},video:false,});
			this.source = this.context.createMediaStreamSource(this.stream);
			this.analyzer = this.context.createAnalyser();
			this.source.connect(this.analyzer);
			this.data = new Uint8Array(this.analyzer.fftSize);
			if ( this.context.state === 'suspended' ) { this.context.resume(); }
			this.timer = setInterval(()=>{
				this.analyzer.getByteTimeDomainData(this.data);
				const d = Array.from(this.data);
				const pk = Math.min(255,4*d.reduce((acc,c)=>Math.max(acc,Math.abs(c-128)),0));
				$(this.ui_element).css({'--bs-btn-bg':'rgb(0,'+pk+',0)','background-color':'var(--bs-btn-bg)'}); // --bs-btn-bg を使うと btn-outline-success が崩れない
			},1000);
		}
		if ( typeof NativeSpeech != 'undefined' ) {
			this.tooltip.show();
			setTimeout(()=>{ this.tooltip.hide(); },1000);
		}
	}

	async stop() {
		if (this.standalone) {
			clearInterval(this.timer);
			this.timer = 0;
			this.stream.getTracks().forEach((c)=>c.stop());
			this.stream = null;
			this.source.disconnect();
			await this.context.close();
			this.context = null;
			this.data = null;
		}
		$(this.ui_element).removeAttr('data-bs-toggle data-bs-placement title').css('--bs-btn-bg','rgb(0,0,0)');
	}
};

class mic_stream_t {
	config = {
		channles: 1,
		sample_rate: 16000,
		sample_size: 16,
		chunk_size: 16000 
	};

	socket;
	stream;
	context;
	source;
	worklet;
	worklet_resolve;

	constructor(socket) { this.socket = socket; }

	async open() {
		const mic_spec = {
			video:false, 
			audio:{
				channelCount: this.config.channels,
				sampleRate: this.config.sample_rate,
				sampleSize: this.config.sample_size,
				voiceIsolation: true 
			} 
		};
		this.worklet_resolve = undefined;
		this.stream = await navigator.mediaDevices.getUserMedia(mic_spec)
		this.context = new AudioContext({sampleRate: this.config.sample_rate});
		this.context.suspend();
		if ( Math.round(this.context.sampleRate) != this.config.sample_rate ) alert(`mic_stream_t::open() : context.sampleRate=${this.context.sampleRate}`);
		this.source = this.context.createMediaStreamSource(this.stream);
		await this.context.audioWorklet.addModule("./tools/mic-processor.js");
		this.worklet = new AudioWorkletNode(this.context,"mic-processor",{processorOptions:{chunk_size: this.config.chunk_size},});
		this.worklet.port.onmessage = (e)=>{
			if ( typeof this.worklet_resolve == "function" || this.socket.readyState > 1 ) {
				if ( this.socket.readyState == 1 ) this.socket.send(new Int8Array(0)); // 終了通知
				if ( this.context.state === 'running' ) this.context.suspend();
				this.stream.getTracks().forEach((track)=>track.stop());
				this.source.disconnect();
				this.worklet.disconnect();
				if ( typeof this.worklet_resolve == "function" ) this.worklet_resolve();
				return;
			}
			if ( e.data.eventType == "data" && this.socket.readyState == 1 ) this.socket.send(e.data.audioBuffer);
		};
		this.source.connect(this.worklet);
		this.worklet.connect(this.context.destination);
	};

	async start() {
		await this.open();
		if ( this.context.state === 'suspended' ) this.context.resume();
	};

	async stop() {
		let o = Promise.withResolvers();
		this.worklet_resolve = o.resolve;
		await o.promise;
	};
};

//
// 以下は記録として残しておく
//

function save_wav(fname_wav,chunks) {
	const len = chunks.reduce((acc,cur)=>acc+cur.byteLength,0);
	const h = mk_wav_header(bytes_per_sample,channels,sample_rate,len);
	const data = [h,...chunks];
	const b = new Blob(data,{type:"audio/wav"});
	const url = URL.createObjectURL(b);
	const e = document.createElement("a");
	document.body.appendChild(e);
	e.download = fname_wav;
	e.href = url;
	e.click();
	e.remove();
	URL.revokeObjectURL(url);
}

function write_string(dataView,offset,string) { for (let i=0;i<string.length;i++) { dataView.setUint8(offset+i,string.charCodeAt(i)); } }

function mk_wav_header(bytes_per_sample,channels,sample_rate,data_length) {
	const header = new ArrayBuffer(44);
	const view = new DataView(header);
	write_string(view,0,"RIFF"); // RIFF identifier 'RIFF'
	view.setUint32(4,36+data_length,true); // file length minus RIFF identifier length and file description length
	write_string(view,8,"WAVE"); // RIFF type 'WAVE'
	write_string(view,12,"fmt "); // format chunk identifier 'fmt '
	view.setUint32(16,16,true); // format chunk length
	view.setUint16(20,1,true); // sample format (raw)
	view.setUint16(22,1,true); // channel count
	view.setUint32(24,sample_rate,true); // sample rate
	view.setUint32(28,sample_rate*bytes_per_sample*channels,true); // byte rate (sample rate * block align)
	view.setUint16(32,bytes_per_sample*channels,true); // block align (channel count * bytes per sample)
	view.setUint16(34,8*bytes_per_sample,true); // bits per sample
	write_string(view, 36,"data"); // data chunk identifier 'data'
	view.setUint32(40,data_length,true); // data chunk length
	return header;
}
