/**
 * privacy-sheet — 隐私授权弹窗
 *
 * 尺寸全部取自 docs/design/设计规范-v1.0.md：底部弹层、上圆角 --radius-l、主按钮 96rpx 近黑底白字。
 * 组件不持有授权状态，点击后只回调 utils/privacy.js，由它去 resolve 平台请求。
 */
const privacy = require('../../utils/privacy')

Component({
  // 样式隔离由 json 的 styleIsolation 控制（apply-shared），此处不再叠 addGlobalClass

  data: {
    visible: false,
    contractName: '《用户隐私保护指引》',
    /**
     * 必须与实际调用的接口一致，多写一项等同于虚假告知。
     * 当前小程序只用到相册与微信身份两项，位置/麦克风一律不申报。
     */
    items: [
      { key: '相册照片', value: '仅上传你主动选择的照片，用于在你的相框上展示' },
      { key: '微信头像昵称', value: '用于在家庭成员列表中标识你' },
      { key: '相框设备信息', value: '用于显示在线状态与固件版本' }
    ]
  },

  lifetimes: {
    attached() {
      privacy.registerSheet(this)
    },
    detached() {
      privacy.unregisterSheet(this)
    }
  },

  methods: {
    /** 由 utils/privacy 调用，页面不得直接调用 */
    open(contractName) {
      this.setData({
        visible: true,
        contractName: contractName || this.data.contractName
      })
    },

    close() {
      this.setData({ visible: false })
    },

    /** 遮罩层吞掉滚动，防止穿透到页面 */
    noop() {},

    onOpenContract() {
      privacy.openContract()
    },

    /**
     * 用户点了 open-type="agreePrivacyAuthorization" 的按钮。
     * 平台已记录同意，这里只需把 resolve 抛回去，让挂起的 requirePrivacyAuthorize 继续。
     */
    onAgree() {
      this.setData({ visible: false })
      privacy.resolveAgree()
    },

    onDeny() {
      if (!this.data.visible) return
      this.setData({ visible: false })
      privacy.resolveDeny()
    }
  }
})
