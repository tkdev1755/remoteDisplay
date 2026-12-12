//
//  NetworkSetupView.swift
//  remoteDisplaySenderHelper
//
//  Created by Taha Khetib on 30/11/2026.
//

import SwiftUI
import Network
struct NetworkSetupView: View {
    @State var bridgeInspector = BridgeInspector()
    
    var body: some View {
        
        VStack{
            Text("Network Setup")
            Button("Check again", action: {bridgeInspector.checkBridgeParameters()})
            Button("Modify", action: {
                bridgeInspector.updateBridgeConfiguration()
                bridgeInspector.checkBridgeParameters()
            })
            
            NetworkStatusWidget(status : bridgeInspector.networkState.found, title: "Thunderbolt Interface found")
            NetworkStatusWidget(status : bridgeInspector.networkState.up, title: "Thunderbolt interface Up ?")
            NetworkStatusWidget(status : bridgeInspector.networkState.ipOk, title: "Thunderbolt Interface IP : \(bridgeInspector.networkState.ip ?? "-")")
            NetworkStatusWidget(status : bridgeInspector.networkState.mtuOK, title: "Thunderbolt Interface MTU : \(bridgeInspector.networkState.mtu.map(String.init) ?? "-")")
            NetworkStatusWidget(status : bridgeInspector.networkState.isReady, title: "Interface \(bridgeInspector.networkState.isReady ? "Ready": "Not Ready")")
            
        }.onAppear { bridgeInspector.startInterfaceMonitoring() }
        
    }
       
}

struct NetworkStatusWidget: View {
    let status: Bool
    let title: String

    
    private var statusColor: Color {
        return status ? .green : .red
        
    }
    

    
    var body: some View {
        HStack(spacing: 8) {
            Circle()
                .fill(statusColor)
                .frame(width: 10, height: 10)
            

            Text(title)
                .font(.system(size: 12, weight: .medium))
                .foregroundColor(.primary)
            
            
        }
        .padding(10)
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(8)
        .overlay(
            RoundedRectangle(cornerRadius: 8)
                .stroke(Color.gray.opacity(0.2), lineWidth: 1)
        )
    }
}
#Preview {
    NetworkSetupView()
}
