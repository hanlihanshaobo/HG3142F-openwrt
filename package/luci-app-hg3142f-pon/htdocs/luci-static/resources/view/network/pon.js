'use strict';
'require view';
'require form';
'require uci';
'require fs';
'require ui';

function esc(s) {
	return String(s == null ? '' : s).replace(/[&<>"]/g, function(c) {
		return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c];
	});
}

function row(label, value, mono) {
	var shown = (value === 0 || value) ? String(value) : '—';
	return E('tr', { 'class': 'tr' }, [
		E('td', { 'class': 'td left', 'width': '33%' }, [ label ]),
		E('td', { 'class': 'td left' }, [
			E('span', { 'style': mono ? 'font-family:monospace' : '' }, [ shown ])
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

		var statusTable = E('table', { 'class': 'table' }, [
			row(_('PON 数据口'), st.gpondef || 'absent', true),
			row(_('驱动模块数'), st.modules, false),
			row(_('WAN 绑定'), st.wan_device, true)
		]);

		var factoryTable = E('table', { 'class': 'table' }, [
			row(_('设备 SN'), f.sn, true),
			row(_('GPON SN'), f.gpon_sn, true),
			row(_('GPON 认证密码'), f.gpon_password, true),
			row(_('基座 MAC'), f.mac, true),
			row(_('厂商 OUI'), f.oui, true),
			row(_('出厂 PON 模式'), f.pon_flag, false),
			row(_('运营商资产码'), f.apei, true)
		]);

		var statusSection = E('div', { 'class': 'cbi-section' }, [
			E('h3', _('PON 状态')),
			E('div', { 'class': 'cbi-section-node' }, [
				statusTable,
				st.log ? E('pre', { 'style': 'white-space:pre-wrap;max-height:12em;overflow:auto;margin-top:.5em' }, [ st.log ]) : '',
				E('button', {
					'class': 'btn cbi-button cbi-button-action',
					'style': 'margin-top:.5em',
					'click': ui.createHandlerFn(this, function() {
						if (!confirm(_('注意：当前厂商 PON 栈拉起时会导致设备复位。确认继续？')))
							return;
						return fs.exec('/etc/init.d/pon', [ 'start' ]).then(function(res) {
							ui.addNotification(null,
								E('p', {}, _('已触发 PON 启动（退出码 %s），3 秒后刷新状态。').format(res.code)),
								'info');
							window.setTimeout(function() { location.reload(); }, 3000);
						});
					})
				}, _('立即启动 PON'))
			])
		]);

		var factorySection = E('div', { 'class': 'cbi-section' }, [
			E('h3', _('出厂身份（从 factory 分区自动读取）')),
			E('div', { 'class': 'cbi-section-node' }, [
				(f.status === 'ok') ? factoryTable
					: E('p', { 'class': 'alert-message warning' }, [ _('读取 factory 分区失败，可能是分区不可读或型号不匹配。') ])
			])
		]);

		var m = new form.Map('pon', _('PON 管理'),
			_('PON 光口配置。出厂 SN / MAC / GPON 认证参数从 factory 分区（cfgstore）自动读取，无需手工填写。'));

		var s = m.section(form.NamedSection, 'pon', 'pon', _('光口设置'));
		s.anonymous = true;

		var o = s.option(form.Flag, 'enabled', _('开机启动 PON 栈'));
		o.rmempty = false;
		o.default = '0';
		o.description = _('厂商 PON 栈目前拉起时会导致设备复位，默认关闭；确认修复后再开启。');

		o = s.option(form.ListValue, 'mode', _('PON 模式'));
		o.value('gpon', 'GPON');
		o.value('epon', 'EPON');
		o.default = 'gpon';

		return m.render().then(function(formNode) {
			return E('div', {}, [ statusSection, factorySection, formNode ]);
		});
	}
});
