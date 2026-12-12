//
//  previewExtension.swift
//  remoteDisplaySenderHelper
//
//  Created by Taha Khetib on 30/11/2026.
//

import Foundation
extension ProcessInfo {
    static var isRunningForPreview:Bool {return ProcessInfo.processInfo.environment["XCODE_RUNNING_FOR_PREVIEWS"] == "1"}
}
