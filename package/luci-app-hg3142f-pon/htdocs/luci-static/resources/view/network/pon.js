'use strict';
'require view';
'require form';
'require uci';
'require fs';
'require ui';

/*
 * HG3142F PON 管理页
 *
 * 结构参考 PonWRT-TYFZA1 的 luci-app-tyfza1-pon：
 *   顶部状态卡（链路 / 模式 / 驱动 / WAN）+ 分页表单（光链路 / 运营商认证）
 * 本机差异：PON 协议栈是厂商 fhdrv + bcm_pondrv，认证参数由 factory 分区
 * （cfgstore）在出厂时写入，页面上只读展示。
 */

function row(label, value, mono) {
	var shown = (value === 0 || value) ? String(value) : '—';
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td left', 'width': '34%' }, [ label ]),
		E('td', { 'class': 'td left' }, [
			E('span', { 'style': mono ? 'font-family:monospace' : '' }, [ shown ])
		])
	]);
}

function badge(label, value, ok) {
	var shown = (value === 0 || value) ? String(value) : '—';
	return E('div', { 'class': 'ifacebox', 'style': 'min-width:9em;margin-right:.6em' }, [
		E('div', { 'class': 'ifacebox-head center ' + (ok ? 'active' : '') }, [ label ]),
		E('div', { 'class': 'ifacebox-body center' }, [
			E('strong', {}, [ shown ])
		])
	]);
}

return view.extend({
	load: function() {
		return Promise.all([
			uci.load('pon'),
			uci.load('network'),
			this.readFactory(),
			this.readStatus()
		]);
	},

	readFactory: function() {
		return fs.exec('/usr/sbin/hg3142f-cfgstore', [ '--json' ]).then(function(res) {
			try {
				return JSON.parse((res.stdout || '').trim());
			} catch (e) {
				return { status: 'error' };
			}
		}).catch(function() {
			return { status: 'error' };
		});
	},

	readStatus: function() {
		return fs.exec('/usr/sbin/hg3142f-pon-status', []).then(function(res) {
			try {
				return JSON.parse((res.stdout || '').trim());
			} catch (e) {
				return {};
			}
		}).catch(function() {
			return {};
		});
	},

	render: function(data) {
		var f = data[2] || {};
		var st = data[3] || {};
		var up = (st.gpondef && st.gpondef !== 'absent' && st.gpondef !== 'down');

		/* ---------- 顶部状态卡 ---------- */
		var statusCard = E('div', { 'class': 'cbi-section' }, [
			E('h3', {}, [ _('PON 状态') ]),
			E('div', { 'class': 'cbi-section-node' }, [
				E('div', { 'style': 'display:flex;flex-wrap:wrap;gap:.6em;margin-bottom:.8em' }, [
					badge(_('光链路'), up ? _('已就绪') : (st.enabled === '1' ? _('启动失败') : _('未启动')), up),
					badge(_('线路协议'), (st.mode || 'gpon').toUpperCase(), up),
					badge(_('驱动模块'), st.modules, parseInt(st.modules) > 0),
					badge(_('WAN 绑定'), st.wan_device, !!st.wan_device)
				]),
				E('table', { 'class': 'table' }, [
					row(_('数据口'), st.gpondef || 'absent', true),
					row(_('开机自启'), st.enabled === '1' ? _('开启') : _('关闭'), false),
					row(_('内核'), st.kernel || '—', true)
				]),
				st.log ? E('pre', { 'style': 'white-space:pre-wrap;max-height:12em;overflow:auto;margin-top:.6em;font-size:90%' }, [ st.log ]) : '',
				E('button', {
					'class': 'btn cbi-button cbi-button-action',
					'style': 'margin-top:.6em',
					'click': ui.createHandlerFn(this, function() {
						if (!confirm(_('注意：当前厂商 PON 栈拉起时会导致设备复位。确认继续？')))
							return;
						return fs.exec('/etc/init.d/pon', [ 'start' ]).then(function(res) {
							ui.addNotification(null,
								E('p', {}, _('已触发 PON 启动（退出码 %s），3 秒后刷新。').format(res.code)),
								'info');
							window.setTimeout(function() { location.reload(); }, 3000);
						});
					})
				}, _('立即启动 PON'))
			])
		]);

		/* ---------- 配置表单 ---------- */
		var m = new form.Map('pon', _('PON 管理'),
			_('光链路与运营商认证。认证参数由 factory 分区（cfgstore）出厂写入，本页只读展示。'));

		var s = m.section(form.NamedSection, 'pon', 'pon', _('光链路与认证'));
		s.tab('link', _('光链路'));
		s.tab('identity', _('运营商认证'));

		var o = s.taboption('link', form.Flag, 'enabled', _('启用 PON 光链路'));
		o.rmempty = false;
		o.default = '0';
		o.description = _('开启后开机自动拉起厂商 PON 协议栈（fhdrv + bcm_pondrv），生成 gpondef 数据口。');

		o = s.taboption('link', form.ListValue, 'mode', _('线路协议'));
		o.value('gpon', 'GPON · 下行 2.5G / 上行 1.25G（ITU-T G.984）');
		o.value('epon', 'EPON · 1.25G 对称（IEEE 802.3ah）');
		o.default = 'gpon';
		o.rmempty = false;
		o.description = _('按运营商上联制式选择，保存后下次启动生效。');

		o = s.taboption('identity', form.DummyValue, '_sn', _('ONU 序列号（SN）'));
		o.cfgvalue = function() { return f.sn || '—'; };

		o = s.taboption('identity', form.DummyValue, '_gponsn', _('GPON SN'));
		o.cfgvalue = function() {
			if (!f.gpon_sn)
				return '—';
			return f.gpon_sn_hex ? (f.gpon_sn + '  (' + f.gpon_sn_hex + ')') : f.gpon_sn;
		};

		o = s.taboption('identity', form.DummyValue, '_ploam', _('GPON 认证密码（PLOAM）'));
		o.cfgvalue = function() { return f.gpon_password || '—'; };

		o = s.taboption('identity', form.DummyValue, '_mac', _('基座 MAC'));
		o.cfgvalue = function() { return f.mac || '—'; };

		o = s.taboption('identity', form.DummyValue, '_vendor', _('出厂模式 / 厂商 OUI'));
		o.cfgvalue = function() {
			return (f.pon_flag || '—') + ' · ' + (f.oui || '—');
		};

		o = s.taboption('identity', form.DummyValue, '_apei', _('运营商资产码（Apei）'));
		o.cfgvalue = function() { return f.apei || '—'; };

		o = s.taboption('identity', form.DummyValue, '_note', '');
		o.cfgvalue = function() {
			return _('以上参数从 /dev/mtd4（factory/cfgstore）自动读取；更换需由运营商写卡，本页不提供修改。');
		};

		return m.render().then(function(formNode) {
			return E('div', {}, [ statusCard, formNode ]);
		});
	}
});
