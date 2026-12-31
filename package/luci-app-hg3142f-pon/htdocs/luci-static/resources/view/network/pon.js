'use strict';
'require view';
'require form';
'require uci';
'require fs';
'require ui';
'require poll';

function text(value) {
	return document.createTextNode(value == null || value === '' ? '—' : String(value));
}

function section(title, rows) {
	return E('div', { 'class': 'cbi-section' }, [
		E('h3', {}, [ text(title) ]),
		E('table', { 'class': 'table' }, rows.map(function(pair) {
			return E('tr', { 'class': 'tr' }, [
				E('td', { 'class': 'td left', 'width': '34%' }, [ text(pair[0]) ]),
				E('td', { 'class': 'td left' }, [ text(pair[1]) ])
			]);
		}))
	]);
}

function readJSON(path, args) {
	return fs.exec(path, args).then(function(res) {
		if (res.code !== 0)
			return null;
		return JSON.parse(res.stdout);
	}).catch(function() { return null; });
}

function readStatus() {
	return readJSON('/usr/sbin/hg3142f-pon-status', []);
}

function status(st) {
	if (!st)
		return E('p', {}, [ _('无法读取 PON 状态。') ]);
	var port = { absent: _('未创建'), up: _('已启用'), down: _('已停用') };
	var wan = { up: _('已连接'), pending: _('正在连接'), down: _('未连接') };
	return E('div', {}, [
		section(_('光口状态'), [
			[ _('线路协议'), (st.mode || '').toUpperCase() ],
			[ _('数据口 gpondef'), port[st.gpondef] || st.gpondef ],
			[ _('OLT 注册'), _('未知，数据口启用不代表光线路已注册') ],
			[ _('WAN 设备'), st.wan_device ],
			[ _('WAN 协议'), (st.wan_proto || '').toUpperCase() ],
			[ _('WAN 状态'), wan[st.wan_state] || _('未知') ],
			[ _('WAN6 设备'), st.wan6_device ]
		]),
		section(_('数据口统计'), [
			[ _('接收包数'), st.rx_packets ], [ _('发送包数'), st.tx_packets ],
			[ _('接收错误'), st.rx_errors ], [ _('发送错误'), st.tx_errors ]
		])
	]);
}

function hardware(st, f) {
	return E('div', {}, [
		section(_('硬件'), [
			[ _('内核'), st.kernel ], [ _('FPGA 位流'), st.fpga ],
			[ _('FPGA 编号'), st.fpga_id ], [ _('已加载的关键 PON 模块'), st.modules ]
		]),
		f && f.status === 'ok' ? section(_('出厂信息'), [
			[ _('设备序列号'), f.sn ], [ _('基座 MAC'), f.mac ],
			[ _('GPON SN'), f.gpon_sn ], [ _('GPON SN（十六进制）'), f.gpon_sn_hex ],
			[ _('认证密码（PLOAM）'), f.has_gpon_password ? _('已配置') : _('未读取到') ],
			[ _('出厂模式'), f.pon_flag ], [ _('厂商 OUI'), f.oui ],
			[ _('运营商资产码'), f.apei ]
		]) : E('p', {}, [ _('未能从 factory 读取出厂信息。') ])
	]);
}

function notify(message, ok) {
	ui.addNotification(null, E('p', {}, [ text(message) ]), ok ? 'info' : 'error');
}

function diagnostics(st) {
	var writable = L.hasViewPermission() === true && !st.running;
	var ready = writable && st.overlay && st.kernel === '4.19.235' &&
		st.gpondef === 'absent' && st.failures < 2;
	return E('div', {}, [
		section(_('启动诊断'), [
			[ _('开机自启'), st.enabled === '1' ? _('开启') : _('关闭') ],
			[ _('可写 UBIFS overlay'), st.overlay ? _('已挂载') : _('未挂载') ],
			[ _('厂商初始化文件'), st.scratchpad ? _('已存在') : _('未创建') ],
			[ _('连续未完成次数'), st.failures ],
			[ _('当前任务'), st.running ? _('正在启动') : _('空闲') ]
		]),
		st.log ? E('div', {}, [
			E('h4', {}, [ _('上次启动阶段') ]),
			E('pre', {}, [ text(st.log) ])
		]) : '',
		E('p', {}, [ st.failures >= 2
			? _('已停止重试。请通过串口检查启动日志，排除故障后再清除计数。')
			: _('首次初始化可能写入 /data/scratchpad 并重启。手动启动时，重启后请检查上次启动阶段和计数。') ]),
		E('button', {
			'class': 'btn cbi-button', 'disabled': writable ? null : 'disabled',
			'click': ui.createHandlerFn(this, function() {
				return fs.exec('/root/pon/pon50-up.sh', [ '--check' ]).then(function(res) {
					notify(res.code === 0 ? _('槽 2 文件检查通过，未加载驱动。')
						: res.stderr || _('检查失败，请核对内核和槽 2。'), res.code === 0);
				});
			})
		}, _('检查运行环境')), ' ',
		E('button', {
			'class': 'btn cbi-button cbi-button-action', 'disabled': ready ? null : 'disabled',
			'click': ui.createHandlerFn(this, function() {
				if (!confirm(_('启动厂商 GPON 驱动可能导致设备重启。确定继续？')))
					return;
				return fs.exec('/etc/init.d/pon', [ 'start' ]).then(function(res) {
					notify(res.code === 0 ? _('驱动启动完成，请查看光口状态。')
						: _('启动未完成，请检查串口日志。'), res.code === 0);
					window.setTimeout(function() { location.reload(); }, 3000);
				}).catch(function() {
					notify(_('连接中断，设备可能正在重启。请稍后刷新并核对启动阶段。'), false);
				});
			})
		}, _('立即启动 PON'))
	]);
}

return view.extend({
	load: function() {
		this.page = L.env.dispatchpath.slice(-1)[0];
		if (this.page === 'config' || this.page === 'pon')
			return uci.load('pon');

		this.handleSave = this.handleSaveApply = this.handleReset = null;
		if (this.page === 'hardware')
			return Promise.all([ readStatus(), readJSON('/usr/sbin/hg3142f-cfgstore', [ '--json' ]) ]);
		return readStatus();
	},

	render: function(data) {
		if (this.page === 'hardware')
			return hardware(data[0] || {}, data[1]);
		if (this.page === 'diagnostics')
			return data ? diagnostics.call(this, data) : status(null);
		if (this.page !== 'config' && this.page !== 'pon') {
			var box = E('div', {}, [ status(data) ]);
			poll.add(function() {
				return readStatus().then(function(st) { box.replaceChild(status(st), box.firstChild); });
			}, 10);
			return box;
		}

		var m = new form.Map('pon', _('PON 设置'),
			_('需要槽 2 原厂系统。首次初始化可能重启，连续两次未完成后停止尝试。'));
		var s = m.section(form.NamedSection, 'pon', 'pon', _('光链路'));
		var o = s.option(form.Flag, 'enabled', _('开机自动启动 PON'));
		o.rmempty = false;
		o.default = '0';
		o.description = _('关闭自启不会卸载当前运行的驱动。单次启动请前往 ONU → 诊断。');
		o = s.option(form.ListValue, 'mode', _('线路协议'));
		o.value('gpon', 'GPON (ITU-T G.984)');
		o.default = 'gpon';
		o.rmempty = false;
		return m.render();
	}
});
